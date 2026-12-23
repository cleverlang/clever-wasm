#!/usr/bin/env python3
"""Differential conformance: clever-wasm ARM64 JIT vs the verified interpreter.

Every call runs on two fresh instances (interpreter / JIT) through `out/jit_test --batch`, which
asserts bit-exact agreement of the status (trap code), all results, linear memory, memory size
and globals. Suites:

  conformance  the 64 execution cases of tests/conformance/run_conformance.py that the JIT compiles (expected traps
               must trap, expected values must not)
  wasm3_native the multi-memory / memory64 execution cases: the JIT must compile the module
               (compile=0, native=1) and match the interpreter bit-exactly
  adversarial  hand-written trap / edge modules: OOB memory at every width and boundary, large
               offsets, grow-then-access, memory larger than the host reservation, div0 and
               INT_MIN/-1 (variable and constant divisors), br_table OOB indices, call_indirect
               OOB / null / type traps, call-stack and value-stack exhaustion, interpreter
               fallback functions called from native code, multi-value, deep operand stacks,
               many locals, globals, select, upper-bit i32 arguments
  matrix       every i32/i64 unary/binary/compare op x edge operands, in register, immediate
               (both sides) and fused (br_if / if / select / local.set) forms
  fuzz         seeded random well-typed programs (expressions, locals, loops, blocks, br_if,
               br_table, memory, calls), several argument vectors each

Exit status 0 only when there are 0 disagreements. Writes a JSON summary with --json.
"""
import argparse
import json
import os
import random
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "../.."))
sys.path.insert(0, HERE)
import run_conformance  # noqa: E402  (reuses its 64-case execution suite)
import specialize_host_cases  # noqa: E402

M32 = (1 << 32) - 1
M64 = (1 << 64) - 1

# The engine's limits (src/vm_layout.clvr): frames below the first one, and value slots.
DEPTH_CAP, VALUE_CAP = 16382, 258048
DEPTHS = (1023, 1024, 1025, *range(DEPTH_CAP - 2, DEPTH_CAP + 3))


def value_edges(old):
    """Depths around the value-stack limit for a frame that met the former 16384 slots at `old`."""
    at = VALUE_CAP * old // 16384
    return (old - 1, old, old + 1, *range(at - 24, at + 25))



def wat2wasm(wat, td, name):
    src = os.path.join(td, f"{name}.wat")
    out = os.path.join(td, f"{name}.wasm")
    with open(src, "w") as f:
        f.write(wat)
    r = subprocess.run(["wat2wasm", "--enable-all", src, "-o", out], capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"wat2wasm failed on {name}: {r.stderr}\n{wat[:2000]}")
    return out


def run_batch(jit_test, wasm_path, calls, require_native, *, global_callback=False):
    """calls: list of (export, [args], expect) with expect in {None, 'trap', 'ok', int status}."""
    def line(e, args):
        return " ".join([e, *map(str, args)]) + "\n"
    lines = "".join(line(e, args) for e, args, _ in calls)
    cmd = [jit_test, "--batch"] + (["--require-native"] if require_native else []) + [wasm_path]
    # Large batches can fill both stdin and stdout pipes on macOS.
    with tempfile.TemporaryFile(mode="w+") as batch:
        batch.write(lines)
        batch.seek(0)
        env = dict(os.environ, CW_TEST_GLOBAL_CALLBACK=str(int(global_callback))) if global_callback else None
        r = subprocess.run(cmd, stdin=batch, capture_output=True, text=True, env=env)
    if r.returncode not in (0, 1):
        raise RuntimeError(f"jit_test failed ({r.returncode}) on {wasm_path}:\n{r.stdout}\n{r.stderr}")
    out = [l for l in r.stdout.splitlines() if not l.startswith("batch ")]
    if len(out) != len(calls):
        raise RuntimeError(f"jit_test produced {len(out)} lines for {len(calls)} calls on {wasm_path}:\n{r.stdout}\n{r.stderr}")
    results = []
    for (e, args, expect), line in zip(calls, out):
        kv = {}
        for tok in line.split()[1:]:
            if "=" in tok:
                k, v = tok.split("=", 1)
                kv[k] = v
        ok = kv.get("match") == "1" or "skip" in kv
        if kv.get("stage") == "load":  # a module that does not instantiate tests nothing
            ok = expect == "load" and kv.get("match") == "1"
        st = int(kv.get("status", "-1"))
        if expect == "trap" and st == 0:
            ok = False
        if expect == "ok" and st != 0:
            ok = False
        if isinstance(expect, int) and st != expect:
            ok = False
        results.append((e, args, expect, ok, kv, line))
    return results


class Tally:
    def __init__(self):
        self.suites = {}
        self.groups = {}
        self.failures = []

    def add(self, suite, results, group=None):
        new = lambda: {"calls": 0, "agree": 0, "native": 0, "traps": 0, "skipped": 0, "status": {}}
        tallies = [self.suites.setdefault(suite, new())]
        if group:
            tallies.append(self.groups.setdefault(f"{suite}/{group}", new()))
        for e, args, expect, ok, kv, line in results:
            st = kv.get("status", "?")
            for s in tallies:
                s["status"][st] = s["status"].get(st, 0) + 1
                s["calls"] += 1
                s["agree"] += 1 if ok else 0
                s["native"] += 1 if kv.get("native") == "1" else 0
                s["traps"] += 1 if kv.get("status", "0") not in ("0",) and "stage" not in kv else 0
                s["skipped"] += 1 if "skip" in kv else 0
            if not ok:
                self.failures.append((suite, e, args, expect, line))


# --------------------------------------------------------------------------------------------
# 1. The 64 natively compiled execution conformance cases (+30 Wasm 3.0 multi-memory / memory64 calls)
# --------------------------------------------------------------------------------------------

def suite_conformance(td, jit_test, tally):
    for name, data, calls, _aot in run_conformance.build_execution_suite(td):
        p = os.path.join(td, f"conf_{name}.wasm")
        with open(p, "wb") as f:
            f.write(data)
        cs = [(e, [a & M64 for a in args], "trap" if trap else "ok") for e, args, trap in calls]
        if name in run_conformance.INTERP_ONLY_EXEC:
            # Wasm 3.0 multi-memory / memory64 (named for the AOT-C backend, which still refuses them):
            # the JIT compiles the module (compile=0) and runs every call natively, bit-exactly
            # matching the metered interpreter (src/jit_w3_mem.clvr).
            res = run_batch(jit_test, p, cs, require_native=True)
            res = [(e, a, x, ok and kv.get("compile") == "0" and kv.get("native") == "1", kv, line)
                   for e, a, x, ok, kv, line in res]
            tally.add("wasm3_native", res)
        else:
            tally.add("conformance", run_batch(jit_test, p, cs, require_native=True))


# --------------------------------------------------------------------------------------------
# 2. Adversarial modules
# --------------------------------------------------------------------------------------------

LOADS = [  # (export suffix, wat op, result type, width)
    ("i32", "i32.load", "i32", 4), ("i64", "i64.load", "i64", 8),
    ("i32_8s", "i32.load8_s", "i32", 1), ("i32_8u", "i32.load8_u", "i32", 1),
    ("i32_16s", "i32.load16_s", "i32", 2), ("i32_16u", "i32.load16_u", "i32", 2),
    ("i64_8s", "i64.load8_s", "i64", 1), ("i64_8u", "i64.load8_u", "i64", 1),
    ("i64_16s", "i64.load16_s", "i64", 2), ("i64_16u", "i64.load16_u", "i64", 2),
    ("i64_32s", "i64.load32_s", "i64", 4), ("i64_32u", "i64.load32_u", "i64", 4),
]
STORES = [
    ("i32", "i32.store", "i32", 4), ("i64", "i64.store", "i64", 8),
    ("i32_8", "i32.store8", "i32", 1), ("i32_16", "i32.store16", "i32", 2),
    ("i64_8", "i64.store8", "i64", 1), ("i64_16", "i64.store16", "i64", 2), ("i64_32", "i64.store32", "i64", 4),
]


def adv_memory():
    fs = []
    calls = []
    page = 65536
    for sfx, op, ty, w in LOADS:
        for off in (0, 1, 7, 4096, 65535, 65536, 0x7FFFFFFF, 0xFFFFFFFF):
            fs.append(f'(func (export "ld_{sfx}_o{off}") (param i32) (result {ty}) ({op} offset={off} (local.get 0)))')
            for addr in (0, 1, page - w - off - 1, page - w - off, page - w - off + 1, page - 1, page, page + w,
                         2 * page - w - off, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF - w, 0xFFFFFFFF):
                calls.append((f"ld_{sfx}_o{off}", [addr & M32], None))
        # constant address forms
        for addr in (0, page - w, page - w + 1, 0xFFFFFFFF):
            fs.append(f'(func (export "ldc_{sfx}_{addr}") (result {ty}) ({op} offset=3 (i32.const {addr - 3 if addr >= 3 else addr})))')
            calls.append((f"ldc_{sfx}_{addr}", [], None))
    for sfx, op, ty, w in STORES:
        for off in (0, 3, 65535, 0xFFFFFFFF):
            fs.append(f'(func (export "st_{sfx}_o{off}") (param i32 {ty}) (result i64) ({op} offset={off} (local.get 0) (local.get 1)) (i64.load (i32.const 0)))')
            for addr in (0, 5, page - w - off, page - w - off + 1, page - 1, 0x80000000, 0xFFFFFFFF):
                calls.append((f"st_{sfx}_o{off}", [addr & M32, 0x8877665544332211 & (M32 if ty == "i32" else M64)], None))
    data = '(data (i32.const 0) "\\80\\ff\\7f\\01\\fe\\dc\\ba\\98\\76\\54\\32\\10")\n(data (i32.const 65528) "\\01\\02\\03\\04\\05\\06\\07\\88")'
    fs.append('''(func (export "grow_load") (param i32 i32) (result i64)
      (drop (memory.grow (local.get 1))) (i64.load (local.get 0)))''')
    fs.append('''(func (export "grow_store") (param i32 i32) (result i32)
      (drop (memory.grow (local.get 1))) (i32.store (local.get 0) (i32.const 0x5a5a5a5a)) (memory.size))''')
    fs.append('''(func (export "size_after") (param i32) (result i32) (i32.add (memory.grow (local.get 0)) (memory.size)))''')
    fs.append('''(func (export "copy") (param i32 i32 i32) (result i64)
      (memory.copy (local.get 0) (local.get 1) (local.get 2)) (i64.load (i32.const 0)))''')
    fs.append('''(func (export "fill") (param i32 i32 i32) (result i64)
      (memory.fill (local.get 0) (local.get 1) (local.get 2)) (i64.load (local.get 0)))''')
    fs.append('''(func (export "loop_store") (param i32) (result i32) (local i32)
      (block $d (loop $l (br_if $d (i32.ge_u (local.get 1) (local.get 0)))
        (i32.store8 (local.get 1) (local.get 1))
        (local.set 1 (i32.add (local.get 1) (i32.const 1))) (br $l)))
      (i32.load (i32.sub (local.get 0) (i32.const 4))))''')
    # Seed 21, module 864. One incoming edge sets the phi with CSET,
    # the other bypasses that compare. Only the phi value selects the address.
    fs.append('''(func (export "phi_address") (param i32 i32) (local i32)
      (block $done (loop $l
        (br_if $done (i32.ge_u (local.get 2) (i32.const 16)))
        (i32.store (select (local.get 1) (i32.const 0)
          (if (result i32) (i32.clz (local.get 2))
            (then (i32.const 0))
            (else (i32.le_u (local.get 0) (i32.load (i32.const 42))))))
          (i32.const 77))
        (local.set 2 (i32.add (local.get 2) (i32.const 1))) (br $l))))''')
    calls.append(("phi_address", [1, 7], "ok"))
    for a, b in ((1, 0), (2, 1), (2, 3), (0, 65536)):
        calls.append(("grow_load", [65536 * a - 8 + (b & 1), b], None))
    for a, b in ((65536, 1), (65536, 0), (131068, 1), (131069, 1), (196604, 5)):
        calls.append(("grow_store", [a, b], None))
    for d in (0, 1, 2, 3, 0xFFFFFFFF, 0x10000):
        calls.append(("size_after", [d], None))
    for d, s, n in ((8, 0, 4), (0, 4, 8), (65530, 0, 6), (65530, 0, 7), (0, 65530, 7), (0, 0, 0), (65536, 0, 0),
                    (65537, 0, 0), (0xFFFFFFFF, 0, 1), (1, 1, 0xFFFFFFFF)):
        calls.append(("copy", [d, s, n], None))
    # No following load to obscure the zero-length fill's own status.
    fs.append('(func (export "empty_fill") (param i32) local.get 0 i32.const 255 i32.const 0 memory.fill)')
    calls.extend([("empty_fill", [65536], 0), ("empty_fill", [65537], 4), ("copy", [0, 65537, 0], 4)])
    for d, v, n in ((0, 0xAB, 8), (100, 0x1FF, 3), (65535, 1, 1), (65535, 1, 2), (65536, 1, 0), (0xFFFFFFF0, 1, 0x20)):
        calls.append(("fill", [d, v, n], None))
    for n in (4, 100, 65536, 65537):
        calls.append(("loop_store", [n], None))
    # constant stores (0 is stored from the zero register, other constants from a scratch one)
    for ty, op, w in (("i32", "i32.store8", 1), ("i32", "i32.store16", 2), ("i32", "i32.store", 4),
                      ("i64", "i64.store8", 1), ("i64", "i64.store16", 2), ("i64", "i64.store32", 4), ("i64", "i64.store", 8)):
        for cv in (0, 1):
            nm = f"stc{cv}_{op.replace('.', '_')}"
            fs.append(f'(func (export "{nm}") (param i32) (result i64) (i64.store (i32.const 0) (i64.const -1)) '
                      f'(i64.store (i32.const 65528) (i64.const -1)) ({op} offset=1 (local.get 0) ({ty}.const {cv})) '
                      f'(i64.xor (i64.load (i32.const 0)) (i64.load (i32.const 65528))))')
            for addr in (0, 3, 65528, 65535 - w - 1, 65535 - w, 65535 - w + 1, 0xFFFFFFFF):
                calls.append((nm, [addr], None))
    wat = "(module (memory 1 4)\n" + data + "\n" + "\n".join(fs) + ")"
    return wat, calls


def adv_wide_params():
    # Exercise both register banks, the overflow area and slot 32 at direct,
    # indirect and host boundaries. Every slot influences the result in order.
    signatures = [(9, ("f64",)), (32, ("i64", "f32", "f64")),
                  (33, ("i32",)), (48, ("i64",)), (63, ("i32",) * 55 + ("f64", "f32") * 4),
                  (61, ("f64",) * 55 + ("i64",) * 6), (64, ("f64", "i64", "i32", "f32"))]
    types, funcs, entries, calls = [], [], [], []
    for index, (n, pattern) in enumerate(signatures):
        tys = [pattern[k % len(pattern)] for k in range(n)]
        name = f"wide{n}"
        types.append(f'(type $t{n} (func (param {" ".join(tys)}) (result i64)))')
        entries.append(f'${name}')
        body = ["i64.const 0"]
        for k, ty in enumerate(tys):
            body.append(f"i64.const 7 i64.rotl local.get {k}")
            if ty.startswith("f"):
                body.append(f"i{ty[1:]}.reinterpret_{ty}")
            if ty.endswith("32"):
                body.append("i64.extend_i32_u")
            body.append("i64.xor")
        funcs.append(f'(func ${name} (export "{name}") (type $t{n}) {" ".join(body)})')
        # Reversed values create register cycles and memory-to-memory moves.
        args = " ".join(f"local.get {k}" for k in reversed(range(n)))
        params = " ".join(reversed(tys))
        for mode, target in (("direct", f"call ${name}"),
                             ("indirect", f"i32.const {index} call_indirect (type $t{n})")):
            funcs.append(f'(func (export "{mode}{n}") (param {params}) (result i64) {args} {target})')
        for seed in (1, 7, 65535):
            values = [((k + seed) * 0x9e3779b97f4a7c15) % (1 << int(ty[1:])) for k, ty in enumerate(tys)]
            calls += [(name, values, "ok"), (f"direct{n}", values[::-1], "ok"),
                      (f"indirect{n}", values[::-1], "ok")]
    return (f'(module {" ".join(types)} (table {len(entries)} funcref) '
            f'(elem (i32.const 0) {" ".join(entries)}) {" ".join(funcs)})'), calls


def adv_wide_import():
    # In-place expansion must read each argument before overwriting its slot.
    tys = ["f32", "f64", "i64", "i32"] * 16
    args = " ".join(f"local.get {k}" for k in range(len(tys)))
    params = " ".join(tys)
    wat = f"""(module
      (import "test" "fold" (func $fold (param {params}) (result i64)))
      (func (export "callback") (param {params}) (result i64) {args} call $fold))"""
    return wat, [("callback", [((k + seed) * 0x123456789abcdef) % (1 << int(t[1:]))
                              for k, t in enumerate(tys)], "ok") for seed in range(11)]


def adv_numeric_params():
    # The same argument feeds arithmetic, raw stores and a bit-preserving
    # return. An accumulator may also leave a loop before any arithmetic.
    funcs, calls = [], []
    for ty, bits, values in (
        ("f32", "i32", (0, 1, 1 << 31, 0x7F800000, 0x7F800001, 0xFFC00123, 0x3F800001)),
        ("f64", "i64", (0, 1, 1 << 63, 0x7FF0000000000000, 0x7FF0000000000001,
                         0xFFF8000000000123, 0x3FF0000000000001)),
    ):
        name = f"numeric_{ty}"
        funcs.append(f"""(func (export "{name}") (param $value {ty}) (param $n i32) (result {bits} {bits})
          (local $sum {ty}) (local $i i32)
          local.get $value local.set $sum
          block $done loop $next
            local.get $i local.get $n i32.ge_u br_if $done
            i32.const 0 local.get $value {ty}.store
            i32.const 8 local.get $value {ty}.const 2 {ty}.mul {ty}.store
            i32.const 16 local.get $value {ty}.neg {ty}.store
            local.get $sum {ty}.const 1 {ty}.add local.set $sum
            local.get $i i32.const 1 i32.add local.set $i br $next
          end end
          local.get $value {bits}.reinterpret_{ty}
          local.get $sum {bits}.reinterpret_{ty})""")
        calls.extend((name, [x, n], "ok") for x in values for n in (0, 1, 7))
    return "(module (memory 1) " + "\n".join(funcs) + ")", calls


def adv_arm_streams():
    # Dropped computations disappear in SSA. Exercise Tier 2 even when
    # the bytecode matcher cannot see a simple loop at the loop header.
    fs, calls = [], []
    raw = bytes((i * 29 + 42) & 255 for i in range(1024))
    raw = raw[:16] + bytes([42] * 16) + raw[32:]
    data = ''.join(f'\\{x:02x}' for x in raw)
    for ty, step, coeff in [('f64', 8, 0x3ff0000000000001), ('f32', 4, 0x3f800001), ('i32', 4, M32)]:
        for dst in [None, 512, 0, step, 65504]:
            name = f'dot_{ty}' if dst is None else f'axpy_{ty}_{dst}'
            a = f'({ty}.load (local.get 0))'
            b = f'({ty}.load offset=256 (local.get 0))'
            if dst is None:
                body = f'(local.set 2 ({ty}.add (local.get 2) ({ty}.mul {a} {b})))'
            else:
                body = f'({ty}.store offset={dst} (local.get 0) ({ty}.add ({ty}.mul {a} (local.get 2)) {b}))'
            fs.append(f'''(func (export "{name}") (param i32 i32 {ty}) (result {ty})
              (loop $l (drop (i32.const 0)) {body}
                (br_if $l (i32.lt_u (local.tee 0 (i32.add (local.get 0) (i32.const {step}))) (local.get 1))))
              (local.get 2))''')
            for p, end in [(0, 0), (0, 16), (0, 17), (1, 33), (0, 64), (3, 127), (0, 255),
                           (65012, 65200), (65532, 65535), (M32, M32)]:
                calls.append((name, [p, end, coeff], None))
            if ty != 'i32':
                for val in ([1, 1 << 63, 0x7ff0000000000001] if step == 8 else [1, 1 << 31, 0x7f800001]):
                    calls.append((name, [0, 128, val], None))
    fs.append('''(func (export "count") (param i32 i32 i32) (result i32)
      (loop $l
        (local.set 2 (i32.add (local.get 2) (i32.eq (i32.load8_u (local.get 0)) (i32.const 42))))
        (br_if $l (i32.lt_u (local.tee 0 (i32.add (local.get 0) (i32.const 1))) (local.get 1))))
      (local.get 2))''')
    for start, end in [(0, 1), (0, 16), (0, 17), (16, 33), (3, 999), (65519, 65536),
                       (65519, 65537), (M32, 100)]:
        calls.append(('count', [start, end, M32], 'ok' if start < 65536 and end <= 65536 else 4))
    for ty, width in [('i32', 32), ('i64', 64)]:
        for k in [1, width // 2, width - 1]:
            name = f'join_{ty}_{k}'
            fs.append(f'''(func (export "{name}") (param {ty} {ty} i32) (result {ty})
              (loop $l
                (local.set 0 ({ty}.or ({ty}.shr_u (local.get 0) ({ty}.const {k}))
                                      ({ty}.shl (local.get 1) ({ty}.const {width-k}))))
                (local.set 1 ({ty}.or ({ty}.and (local.get 1) ({ty}.const {(1<<k)-1}))
                                      ({ty}.shl (local.get 0) ({ty}.const {k}))))
                (br_if $l (local.tee 2 (i32.sub (local.get 2) (i32.const 1)))))
              ({ty}.xor (local.get 0) (local.get 1)))''')
            calls.extend((name, [a, b, n], 'ok') for a, b in [(0xabbadaba, 42), (5, (1 << width)-1)] for n in (1, 5))
        for op, expr in [
            ('invert', f'({ty}.xor (local.get 0) ({ty}.xor (local.get 1) ({ty}.const -1)))'),
            ('negate', f'(select ({ty}.sub ({ty}.const 0) (local.get 0)) (local.get 0) (local.get 2))'),
            ('insert', f'({ty}.or ({ty}.and (local.get 0) ({ty}.const -256)) '
                       f'({ty}.shr_u (local.get 1) ({ty}.const {width - 8})))'),
        ]:
            name = f'{op}_{ty}'
            fs.append(f'''(func (export "{name}") (param {ty} {ty} i32 i32) (result {ty})
              (loop $l (local.set 0 {expr})
                (local.set 1 ({ty}.add (local.get 1) ({ty}.const 1)))
                (br_if $l (local.tee 3 (i32.sub (local.get 3) (i32.const 1)))))
              (local.get 0))''')
            calls.extend((name, [a, (1 << width) - 7, c, 3], 'ok')
                         for a in (0, 1, 1 << (width - 1), 0x12345678) for c in (0, 1))
    for sign in ['s', 'u']:
        for op in ['add', 'sub']:
            name = f'long_{op}_{sign}'
            fs.append(f'''(func (export "{name}") (param i32 i32 i64 i32) (result i64)
              (loop $l
                (local.set 2 (i64.{op} (local.get 2) (i64.mul
                  (i64.extend_i32_{sign} (local.get 0)) (i64.extend_i32_{sign} (local.get 1)))))
                (local.set 1 (i32.add (local.get 1) (i32.const 1)))
                (br_if $l (local.tee 3 (i32.sub (local.get 3) (i32.const 1)))))
              (local.get 2))''')
            calls.extend((name, [a, b, M64, 7], 'ok') for a in (0, M32, 1 << 31) for b in (1, M32, 1 << 31))
    return f'(module (memory 1) (data (i32.const 0) "{data}")\n' + '\n'.join(fs) + ')', calls


def adv_bigmem():
    # Memory grown right up to the host reservation (4 MiB = 64 pages; declared max 100): grow
    # past the reservation must fail with -1 in both engines, and accesses are bounded by the
    # committed size (the JIT reloads its limit register after every grow).
    lim = 4 * 1024 * 1024
    wat = '''(module (memory 60 100)
      (func (export "ld") (param i32 i32) (result i32) (drop (memory.grow (local.get 1))) (i32.load (local.get 0)))
      (func (export "st") (param i32 i32) (result i32) (drop (memory.grow (local.get 1))) (i64.store (local.get 0) (i64.const -1)) (memory.size))
      (func (export "grow2") (param i32 i32) (result i32) (i32.add (memory.grow (local.get 0)) (memory.grow (local.get 1)))))'''
    calls = [("ld", [a, g], None) for g in (0, 3, 4, 5) for a in (0, 60 * 65536 - 4, 60 * 65536, lim - 4, lim - 3, lim)]
    calls += [("st", [a, g], None) for g in (4, 5) for a in (lim - 8, lim - 7)]
    calls += [("grow2", [a, b], None) for a, b in ((4, 0), (4, 1), (3, 1), (5, 0), (0, 0), (2, 2))]
    return wat, calls


def adv_div():
    fs = []
    calls = []
    ops32 = ["div_s", "div_u", "rem_s", "rem_u"]
    e32 = [0, 1, 2, 3, 7, M32, M32 - 6, 0x80000000, 0x7FFFFFFF, 0x80000001]
    e64 = [0, 1, 2, 7, M64, M64 - 6, 1 << 63, (1 << 63) - 1, (1 << 63) + 1, 0x100000000]
    for ty, edges in (("i32", e32), ("i64", e64)):
        for op in ops32:
            fs.append(f'(func (export "{ty}_{op}") (param {ty} {ty}) (result {ty}) ({ty}.{op} (local.get 0) (local.get 1)))')
            for a in edges:
                for b in edges:
                    calls.append((f"{ty}_{op}", [a, b], None))
            for c in (0, 1, -1, 2, 7, -7, 8, 1 << 20, -(1 << 31) if ty == "i32" else -(1 << 63)):
                n = f"{ty}_{op}_c{c & (M32 if ty == 'i32' else M64):x}"
                fs.append(f'(func (export "{n}") (param {ty}) (result {ty}) ({ty}.{op} (local.get 0) ({ty}.const {c})))')
                for a in edges:
                    calls.append((n, [a], None))
                n2 = f"{ty}_{op}_lc{c & (M32 if ty == 'i32' else M64):x}"
                fs.append(f'(func (export "{n2}") (param {ty}) (result {ty}) ({ty}.{op} ({ty}.const {c}) (local.get 0)))')
                for a in edges:
                    calls.append((n2, [a], None))
    # constant-folded-looking operations on both constants
    fs.append('(func (export "cc_ovf") (result i32) (i32.div_s (i32.const 0x80000000) (i32.const -1)))')
    fs.append('(func (export "cc_rem") (result i32) (i32.rem_s (i32.const 0x80000000) (i32.const -1)))')
    fs.append('(func (export "cc_z") (result i64) (i64.rem_u (i64.const 5) (i64.const 0)))')
    calls += [("cc_ovf", [], 3), ("cc_rem", [], "ok"), ("cc_z", [], 2)]
    return "(module\n" + "\n".join(fs) + ")", calls


def adv_control():
    wat = r'''(module
  (func (export "bt") (param i32) (result i32)
    (block $d (result i32)
      (block $c (result i32)
        (block $b (result i32)
          (block $a (result i32)
            (i32.const 100) (local.get 0) (br_table $a $b $c $d))
          (i32.const 1) (i32.add) (br $d))
        (i32.const 2) (i32.add) (br $d))
      (i32.const 3) (i32.add)))
  (func (export "bt_count") (param $n i32) (result i32) (local $i i32) (local $acc i32)
    (block $exit
      (loop $top
        (br_if $exit (i32.ge_u (local.get $i) (local.get $n)))
        (block $two
          (block $one
            (block $zero
              (br_table $zero $one $two (i32.rem_u (local.get $i) (i32.const 5))))
            (local.set $acc (i32.add (local.get $acc) (i32.const 1))))
          (local.set $acc (i32.add (local.get $acc) (i32.const 10))))
        (local.set $acc (i32.add (local.get $acc) (i32.const 100)))
        (local.set $i (i32.add (local.get $i) (i32.const 1)))
        (br $top)))
    (local.get $acc))
  (func (export "bt_i64") (param i32 i64) (result i64)
    (block $b (result i64)
      (block $a (result i64)
        (local.get 1) (local.get 0) (br_table $a $b $a $b $b))
      (i64.const 7) (i64.mul)))
  (func (export "bt_loop") (param $n i32) (result i32) (local $s i32)
    (loop $l
      (local.set $s (i32.add (local.get $s) (local.get $n)))
      (local.set $n (i32.sub (local.get $n) (i32.const 1)))
      (block $x (br_table $l $x (i32.eqz (local.get $n)))))
    (local.get $s))
  (func (export "bt_one") (param i32) (result i32)
    (block $a (br_table $a (local.get 0))) (i32.const 9))
  (func (export "brif_val") (param i32 i32) (result i32)
    (block $b (result i32)
      (drop (br_if $b (i32.mul (local.get 1) (i32.const 3)) (local.get 0)))
      (i32.const 77)))
  (func (export "nested") (param i32) (result i32) (local i32)
    (block $o (result i32)
      (loop $l (result i32)
        (local.set 1 (i32.add (local.get 1) (i32.const 1)))
        (if (result i32) (i32.gt_u (local.get 1) (local.get 0))
          (then (br $o (i32.mul (local.get 1) (i32.const 2))))
          (else (br_if $l (i32.ne (i32.rem_u (local.get 1) (i32.const 1000)) (i32.const 999))) (local.get 1))))))
  (func (export "ifelse") (param i32 i64 i64) (result i64)
    (if (result i64) (local.get 0) (then (i64.add (local.get 1) (local.get 2))) (else (i64.sub (local.get 1) (local.get 2)))))
  (func (export "unreach") (param i32) (result i32)
    (if (local.get 0) (then unreachable)) (i32.const 5))
  (func (export "early_ret") (param i32) (result i32)
    (block (br_if 0 (local.get 0)) (return (i32.const 11))) (i32.const 22))
  (func (export "ret_deep") (param i32) (result i64)
    (i64.const 1) (i64.const 2)
    (if (local.get 0) (then (return (i64.const 3))))
    (i64.add))
  (func $two (result i32 i64) (i32.const 0x7fffffff) (i64.const -2))
  (func (export "multi") (result i32 i64) (call $two))
  (func (export "multi_add") (result i64) (local i64) (call $two) (local.set 0) (i64.extend_i32_u) (local.get 0) (i64.add))
  (func (export "sel32") (param i32 i32 i32) (result i32) (select (local.get 0) (local.get 1) (local.get 2)))
  (func (export "sel64") (param i64 i64 i32) (result i64) (select (local.get 0) (local.get 1) (local.get 2)))
  (func (export "sel_cmp") (param i64 i64) (result i64) (select (local.get 0) (local.get 1) (i64.lt_s (local.get 0) (local.get 1))))
  (func (export "sel_t") (param i32 i32) (result i64) (select (result i64) (i64.const -1) (i64.const 1) (i32.ge_u (local.get 0) (local.get 1))))
)'''
    calls = [("bt", [i], None) for i in (0, 1, 2, 3, 4, 5, 1000, 0x7FFFFFFF, 0x80000000, M32)]
    calls += [("bt_count", [n], None) for n in (0, 1, 5, 17, 1000)]
    calls += [("bt_i64", [i, 0x123456789], None) for i in (0, 1, 2, 3, 4, 9, M32)]
    calls += [("bt_loop", [n], None) for n in (1, 2, 10, 1000)]
    calls += [("bt_one", [i], None) for i in (0, 1, M32)]
    calls += [("brif_val", [c, v], None) for c in (0, 1, 2, M32) for v in (5, M32)]
    calls += [("nested", [n], None) for n in (0, 5, 998, 999, 1000, 5000)]
    calls += [("ifelse", [c, 1 << 63, 1], None) for c in (0, 1, 0x80000000)]
    calls += [("unreach", [0], "ok"), ("unreach", [1], 1), ("unreach", [M32], 1)]
    calls += [("early_ret", [c], None) for c in (0, 1)] + [("ret_deep", [c], None) for c in (0, 1)]
    calls += [("multi", [], "ok"), ("multi_add", [], None)]
    calls += [("sel32", [a, b, c], None) for a, b in ((1, 2), (M32, 0)) for c in (0, 1, M32, 0x80000000)]
    calls += [("sel64", [M64, 3, c], None) for c in (0, 1, 2)]
    calls += [("sel_cmp", [a, b], None) for a, b in ((1, 2), (M64, 0), (0, M64), (1 << 63, (1 << 63) - 1))]
    calls += [("sel_t", [a, b], None) for a, b in ((1, 2), (2, 1), (M32, 0))]
    return wat, calls


def adv_calls():
    many = " ".join(["i64"] * 40)
    wide_locals = "(local " + " ".join(["i64"] * 1000) + ")"
    # Callees the JIT must leave to the interpreter (called natively through their fallback stub):
    # > JIT_MAX_FN_INSNS lowered instructions, and > JIT_MAX_DEPTH operand-stack depth.
    long_body = "(local.get 0)" + " (i32.const 3) (i32.add)" * 16500
    deep_body = "".join(f"(i32.add (i32.const {k}) " for k in range(300)) + "(local.get 0)" + ")" * 300
    sum_many = "(i64.const 0)" + "".join(f" (local.get {k}) (i64.add)" for k in range(1, 40))
    wat = f'''(module
  (type $ii (func (param i32) (result i32)))
  (type $iii (func (param i32 i32) (result i32)))
  (type $v (func))
  (table 8 funcref)
  (elem (i32.const 0) $f0 $f1 $add $nop $nine $wide)
  (global $g (mut i64) (i64.const 0))
  (global $k i32 (i32.const 12345))
  (func $f0 (type $ii) (i32.add (local.get 0) (i32.const 1)))
  (func $f1 (type $ii) (i32.mul (local.get 0) (global.get $k)))
  (func $add (type $iii) (i32.add (local.get 0) (local.get 1)))
  (func $nop (type $v) (global.set $g (i64.add (global.get $g) (i64.const 1))))
  (func $nine (param i32 i32 i32 i32 i32 i32 i32 i32 i32) (result i32) (i32.sub (local.get 8) (local.get 0)))
  (func $wide (type $ii) {wide_locals}
    (local.set 999 (i64.extend_i32_u (local.get 0)))
    (i32.wrap_i64 (i64.add (local.get 999) (i64.const 1000))))
  (func $long (type $ii) {long_body})
  (func $deep (type $ii) {deep_body})
  (elem (i32.const 7) $long)
  (func (export "call_long") (param i32) (result i32) (i32.mul (call $long (local.get 0)) (i32.const 3)))
  (func (export "call_deep") (param i32) (result i32) (i32.sub (call $deep (local.get 0)) (i32.const 1)))
  (func (export "ci_long") (param i32) (result i32) (call_indirect (type $ii) (local.get 0) (i32.const 7)))
  (func $rl (export "rec_long") (param i32) (result i32)
    (if (result i32) (i32.eqz (local.get 0)) (then (call $long (i32.const 0)))
      (else (i32.add (call $long (local.get 0)) (call $rl (i32.sub (local.get 0) (i32.const 1)))))))
  (func (export "ci") (param i32 i32) (result i32) (call_indirect (type $ii) (local.get 1) (local.get 0)))
  (func (export "ci2") (param i32 i32 i32) (result i32) (call_indirect (type $iii) (local.get 1) (local.get 2) (local.get 0)))
  (func (export "civ") (param i32) (result i64) (call_indirect (type $v) (local.get 0)) (global.get $g))
  (func (export "call_wide") (param i32) (result i32) (i32.add (call $wide (local.get 0)) (i32.const 1)))
  (func (export "call_nine") (param i32) (result i32)
    (call $nine (i32.const 1) (i32.const 2) (i32.const 3) (i32.const 4) (i32.const 5) (i32.const 6) (i32.const 7) (i32.const 8) (local.get 0)))
  (func $rec (export "rec") (param i32) (result i32)
    (if (result i32) (i32.eqz (local.get 0)) (then (i32.const 0))
      (else (i32.add (i32.const 1) (call $rec (i32.sub (local.get 0) (i32.const 1)))))))
  (func $recw (export "recw") (param i32) (result i64) (local {many})
    (local.set 39 (i64.extend_i32_u (local.get 0)))
    (if (result i64) (i32.eqz (local.get 0)) (then (i64.const 0))
      (else (i64.add (local.get 39) (call $recw (i32.sub (local.get 0) (i32.const 1)))))))
  (func $recd (export "recd") (param i32) (result i32)
    (i32.add (i32.const 1) (i32.add (i32.const 2) (i32.add (i32.const 3) (i32.add (i32.const 4)
      (i32.add (i32.const 5) (i32.add (i32.const 6) (i32.add (i32.const 7) (i32.add (i32.const 8)
        (i32.add (i32.const 9) (i32.add (i32.const 10)
          (if (result i32) (i32.eqz (local.get 0)) (then (i32.const 0)) (else (call $recd (i32.sub (local.get 0) (i32.const 1))))))))))))))))
  (func $mut (export "mutual") (param i32) (result i32)
    (if (result i32) (i32.lt_u (local.get 0) (i32.const 2)) (then (local.get 0))
      (else (call_indirect (type $ii) (i32.sub (local.get 0) (i32.const 1)) (i32.const 6)))))
  (elem (i32.const 6) $mut)
  (func (export "many_locals") (param i64) (result i64) (local {" ".join(["i64"] * 39)})
    {"".join(f"(local.set {k} (i64.add (local.get {k-1}) (i64.const {k * 7919})))" for k in range(1, 40))}
    {sum_many})
  (func (export "deep_expr") (param i32 i32) (result i32)
    {"".join("(i32.add (local.get 0) " for _ in range(30))}(local.get 1){")" * 30})
  (func (export "deep_expr64") (param i64 i64) (result i64)
    {"".join(f"(i64.xor (i64.mul (local.get 0) (i64.const {2 * k + 1})) " for k in range(20))}(local.get 1){")" * 20})
  (func (export "globals") (param i64) (result i64)
    (global.set $g (i64.add (global.get $g) (local.get 0)))
    (global.set $g (i64.mul (global.get $g) (i64.const 3)))
    (i64.add (global.get $g) (i64.extend_i32_s (global.get $k))))
)'''
    calls = [("ci", [i, 5], None) for i in (0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 1023, 1024, 0x80000000, M32)]
    calls += [("ci2", [i, 7, 9], None) for i in (0, 2, 3, 7, 8)]
    calls += [("civ", [i], None) for i in (3, 0, 7, 8)]
    calls += [("call_wide", [n], None) for n in (0, 5, M32)]
    calls += [("call_long", [n], None) for n in (0, 5, M32)] + [("call_deep", [n], None) for n in (0, 7, M32)]
    calls += [("ci_long", [n], None) for n in (1, 9)] + [("rec_long", [n], None) for n in (0, 3, 200, 255, 256, 300)]
    calls += [("call_nine", [n], None) for n in (0, 100)]
    calls += [("rec", [n], None) for n in (0, 1, 100, 250, 254, 255, 256, 257, 258, 300, *DEPTHS, 100000)]
    calls += [("recw", [n], None) for n in (0, 10, 50, 90, 95, 96, 97, 98, 99, 100, 101, 102, 200, 255, 256, 1000)]
    calls += [("recd", [n], None) for n in (0, 10, 200, 255, 256, 300)]
    calls += [("mutual", [n], None) for n in (0, 1, 2, 100, 255, 256, 257, 1000)]
    calls += [("many_locals", [v], None) for v in (0, 1, M64)]
    calls += [("deep_expr", [3, 4], None), ("deep_expr", [M32, M32], None)]
    calls += [("deep_expr64", [0x123456789ABCDEF, 42], None), ("deep_expr64", [M64, 1], None)]
    calls += [("globals", [v], None) for v in (0, 5, M64)]
    return wat, calls


def adv_upper_bits():
    wat = '''(module
      (func (export "ext") (param i32) (result i64) (i64.extend_i32_u (local.get 0)))
      (func (export "exts") (param i32) (result i64) (i64.extend_i32_s (local.get 0)))
      (func (export "add") (param i32 i32) (result i32) (i32.add (local.get 0) (local.get 1)))
      (func (export "shr") (param i32 i32) (result i32) (i32.shr_u (local.get 0) (local.get 1)))
      (func (export "cmp") (param i32 i32) (result i32) (i32.lt_u (local.get 0) (local.get 1)))
      (func (export "mix") (param i64 i32) (result i64) (i64.add (local.get 0) (i64.extend_i32_u (local.get 1)))))'''
    big = [0x100000005, 0xFFFFFFFF00000001, M64, 1 << 32]
    calls = [("ext", [v], None) for v in big] + [("exts", [v], None) for v in big]
    calls += [("add", [v, 1], None) for v in big] + [("shr", [1 << 40, 4], None)]
    calls += [("cmp", [0x100000001, 2], None), ("mix", [M64, 0x100000001], None), ("mix", [1 << 40, 7], None)]
    return wat, calls


def adv_leafregs():
    """Leaf functions whose locals outnumber x8..x14: locals also live in the operand registers
    x_k above max(maxDepth, nParams, nResults) and in callee-saved x19..x23. Every combination of
    parameter count, result count (multi-value) and operand-stack depth moves that boundary; each
    function mixes all of its locals into every result, rotates them through a loop (like a hash
    round), branches with values, and returns from inside a block, so any clobbered or
    mis-assigned home changes a result."""
    fs, calls = [], []
    for np_ in (0, 1, 3, 6, 8):
        for nr in (1, 2, 4):
            for depth in (1, 3, 5, 7, 9):
                nl = 18
                name = f"leaf_p{np_}_r{nr}_d{depth}"
                params = " ".join(["i32"] * np_)
                ty = (f"(param {params}) " if np_ else "") + "(result " + " ".join(["i32"] * nr) + ")"
                locs = "(local " + " ".join(["i32"] * nl) + ")"
                L = lambda k: np_ + k  # noqa: E731
                body = []
                for k in range(nl):
                    src = f"(local.get {k % np_})" if np_ else "(i32.const 7)"
                    body.append(f"(local.set {L(k)} (i32.add {src} (i32.const {k * 0x9E3779B1 & 0xFFFFFFFF})))")
                # an expression of operand-stack depth `depth` (right-nested adds) whose innermost
                # operand is a unary op: it writes x_{maxDepth-1} (pushes alone are lazy and write no
                # register), while every local is live
                un = ("i32.clz", "i32.popcnt", "i32.eqz", "i32.extend8_s", "i32.ctz")[depth % 5]
                expr = f"({un} (local.get {L(depth % nl)}))"
                for k in range(depth - 1):
                    expr = f"(i32.add (i32.mul (local.get {L(k)}) (i32.const {2 * k + 3})) {expr})"
                rot = " ".join(f"(local.set {L(k)} (local.get {L(k + 1)}))" for k in range(nl - 1))
                body.append(f"""(block $out (loop $top
                  (br_if $out (i32.ge_u (local.get {L(nl - 1)}) (i32.const 0x7FFFFFFF)))
                  (local.set {L(0)} (i32.xor (local.get {L(0)}) {expr}))
                  (local.set {L(nl - 1)} (i32.rotl (local.get {L(0)}) (i32.const 5)))
                  {rot}
                  (local.set {L(2)} (i32.add (local.get {L(2)}) (i32.const 1)))
                  (br_if $top (i32.and (local.get {L(2)}) (i32.const 7)))))""")
                mix = "(i32.const 0)"
                for k in range(nl):
                    mix = f"(i32.add (i32.rotl {mix} (i32.const 3)) (local.get {L(k)}))"
                outs = []
                for r in range(nr):
                    outs.append(f"(i32.xor {mix} (i32.const {r + 1}))" if r == 0 else f"(i32.add (local.get {L(r)}) (local.get {L(nl - 1 - r)}))")
                vals = " ".join(outs)
                # return early (from inside a block) when the first param is odd
                early = f"(if (i32.and (local.get 0) (i32.const 1)) (then (return {vals})))" if np_ else ""
                fs.append(f'(func (export "{name}") {ty} {locs} {" ".join(body)} {early} {vals})')
                argsets = [[0] * np_, [(0x9E3779B9 * (j + 1) + 17 * depth) & M32 for j in range(np_)],
                           [(M32 - j) for j in range(np_)], [(j * 3 + 1) for j in range(np_)]]
                calls += [(name, a, None) for a in argsets]
    wat = "(module\n" + "\n".join(fs) + ")"
    return wat, calls


def adv_ifconv():
    """if/else whose arms only compute and set locals: the JIT turns the convertible ones into
    csel (both arms run), so every arm-selection rule is exercised on both sides: single and two
    locals, i32 / i64, conditions from a value, a compare (constant on either side) and eqz,
    arms reading the locals they write, constant arms, a pending lazy read of the written local
    below the if, operand positions >= 8 (frame slots), memory-homed locals (non-leaf), a join
    shared with another branch; and the non-convertible ones (an arm that traps -- div by zero,
    out-of-bounds load -- must not trap when the other arm runs; rotl by a variable, ctz,
    compare, tee, call, nested if, over-long arms, br out of an arm)."""
    I = "(param $a i32) (param $b i32) (param $c i32) (result i64)"
    L = "(local $x i32) (local $y i32)"
    ret = "(i64.or (i64.shl (i64.extend_i32_u (local.get $x)) (i64.const 32)) (i64.extend_i32_u (local.get $y)))"
    init = "(local.set $x (local.get $b)) (local.set $y (local.get $c))"

    def f(name, body, sig=I, loc=L, r=ret):
        return f'(func (export "{name}") {sig} {loc} {body} {r})'

    def ite(cond, then, els):
        return f"(if {cond} (then {then}) (else {els}))"
    fs = [
        # convertible
        f("val_single", init + ite("(i32.and (local.get $a) (i32.const 1))",
          "(local.set $x (i32.xor (i32.shr_u (local.get $x) (i32.const 1)) (i32.const 0xEDB88320)))",
          "(local.set $x (i32.shr_u (local.get $x) (i32.const 1)))")),
        f("val_raw", init + ite("(local.get $a)", "(local.set $x (i32.add (local.get $b) (local.get $c)))",
                                "(local.set $x (i32.sub (local.get $b) (local.get $c)))")),
        f("cmp_lt_s", init + ite("(i32.lt_s (local.get $a) (local.get $b))", "(local.set $x (i32.add (local.get $a) (i32.const 1)))",
                                 "(local.set $x (i32.sub (local.get $a) (i32.const 1)))")),
        f("cmp_constleft", init + ite("(i32.gt_u (i32.const 100) (local.get $a))", "(local.set $x (i32.mul (local.get $a) (i32.const 3)))",
                                      "(local.set $x (i32.or (local.get $a) (i32.const 0x10000)))")),
        f("cmp_imm_neg", init + ite("(i32.ne (local.get $a) (i32.const -5))", "(local.set $x (local.get $c))",
                                    "(local.set $x (local.get $b))")),
        f("eqz32", init + ite("(i32.eqz (local.get $a))", "(local.set $x (i32.const 5))", "(local.set $x (i32.const 7))")),
        f("two_lt", init + ite("(i32.lt_s (local.get $a) (local.get $b))", "(local.set $x (i32.add (local.get $c) (i32.const 1)))",
                               "(local.set $y (i32.sub (local.get $c) (i32.const 1)))")),
        f("two_swap", init + ite("(local.get $a)", "(local.set $x (local.get $y))", "(local.set $y (local.get $x))")),
        f("two_self", init + ite("(i32.ge_u (local.get $a) (local.get $c))", "(local.set $x (i32.add (local.get $x) (local.get $y)))",
                                 "(local.set $y (i32.xor (local.get $y) (local.get $x)))")),
        f("self_ref", init + ite("(local.get $a)", "(local.set $x (i32.add (local.get $x) (i32.const 1)))", "(local.set $x (local.get $x))")),
        f("const_arms", init + ite("(local.get $a)", "(local.set $x (i32.const 0x12345678))", "(local.set $x (i32.const -1))")),
        f("pending_below", init + "(local.set $y (i32.add (local.get $x) (block (result i32) " +
          ite("(local.get $a)", "(local.set $x (i32.mul (local.get $x) (i32.const 7)))", "(local.set $x (i32.const 3))") +
          " (local.get $x))))"),
        f("pending_two", init + "(local.set $x (i32.sub (local.get $y) (i32.add (local.get $x) (block (result i32) " +
          ite("(i32.lt_u (local.get $a) (i32.const 10))", "(local.set $x (local.get $y))", "(local.set $y (local.get $x))") +
          " (i32.mul (local.get $x) (local.get $y))))))"),
        f("deep_stack", init + "(local.set $y " + "".join(f"(i32.add (i32.mul (local.get $b) (i32.const {k + 2})) " for k in range(10)) +
          "(block (result i32) " + ite("(i32.and (local.get $a) (i32.const 2))", "(local.set $x (i32.rotr (local.get $x) (local.get $c)))",
                                       "(local.set $x (i32.shl (local.get $x) (local.get $c)))") + " (local.get $x))" + ")" * 10 + ")"),
        f("unary", init + ite("(local.get $a)", "(local.set $x (i32.add (i32.clz (local.get $b)) (i32.popcnt (local.get $c))))",
                              "(local.set $x (i32.extend8_s (i32.wrap_i64 (i64.extend_i32_s (local.get $c)))))")),
        f("rotl_const", init + ite("(local.get $a)", "(local.set $x (i32.rotl (local.get $b) (i32.const 5)))",
                                   "(local.set $x (i32.rotl (local.get $c) (i32.const 27)))")),
        f("bin32a", init + ite("(i32.and (local.get $a) (i32.const 4))",
          "(local.set $x (i32.shr_s (i32.or (i32.mul (local.get $b) (local.get $c)) (local.get $x)) (local.get $c)))",
          "(local.set $x (i32.shr_u (i32.xor (i32.sub (local.get $b) (local.get $c)) (local.get $y)) (local.get $b)))")),
        f("bin32b", init + ite("(i32.and (local.get $a) (i32.const 8))",
          "(local.set $x (i32.rotr (i32.and (local.get $b) (local.get $y)) (local.get $c)))",
          "(local.set $x (i32.shl (i32.add (local.get $b) (local.get $c)) (local.get $x)))")),
        f("max_len", init + ite("(local.get $a)",
          "(local.set $x (i32.clz (i32.add (i32.add (i32.add (local.get $b) (local.get $c)) (local.get $y)) (local.get $x))))",
          "(local.set $x (i32.popcnt (i32.sub (i32.sub (i32.sub (local.get $b) (local.get $c)) (local.get $y)) (local.get $x))))")),
        f("join_other", init + "(block $o (br_if $o (i32.eq (local.get $a) (i32.const 99))) " +
          ite("(i32.and (local.get $a) (i32.const 1))", "(local.set $x (i32.const 11))", "(local.set $x (i32.const 22))") + ")"),
        f("in_loop", init + "(local.set $y (i32.const 0)) (block $d (loop $l (br_if $d (i32.ge_u (local.get $y) (i32.const 40))) " +
          ite("(i32.and (local.get $x) (i32.const 1))",
              "(local.set $x (i32.xor (i32.shr_u (local.get $x) (i32.const 1)) (local.get $c)))",
              "(local.set $x (i32.shr_u (local.get $x) (i32.const 1)))") +
          " (local.set $y (i32.add (local.get $y) (i32.const 1))) (br $l)))"),
        f("i64_eqz", "(local.set $x (local.get $b))" + ite("(i64.eqz (i64.extend_i32_u (local.get $a)))",
          "(local.set $p (i64.rotl (i64.mul (local.get $p) (i64.const 0x9E3779B97F4A7C15)) (i64.const 31)))",
          "(local.set $p (i64.shr_s (i64.sub (local.get $p) (local.get $q)) (i64.const 3)))"),
          loc="(local $x i32) (local $y i32) (local $p i64) (local $q i64)", r="(i64.xor (local.get $p) (i64.extend_i32_u (local.get $x)))"),
        f("i64_two", ite("(i64.lt_s (i64.extend_i32_s (local.get $a)) (i64.const -3))",
          "(local.set $p (i64.add (i64.extend_i32_s (local.get $b)) (i64.const 0x100000000)))",
          "(local.set $q (i64.or (i64.extend_i32_u (local.get $c)) (i64.const 0x8000000000000000)))"),
          loc="(local $x i32) (local $y i32) (local $p i64) (local $q i64)", r="(i64.xor (local.get $p) (i64.rotl (local.get $q) (i64.const 13)))"),
        # memory-homed locals: a non-leaf function with more live locals than callee-saved registers
        f("mem_home", "(local.set $x (local.get $b)) (local.set $y (local.get $c)) " +
          " ".join(f"(local.set $m{k} (i32.add (local.get $b) (i32.const {k})))" for k in range(8)) +
          # a hot loop over m0..m4 takes the callee-saved registers: m5..m7 live in frame slots
          "(local.set $x (i32.const 0)) (block $d (loop $l (br_if $d (i32.ge_u (local.get $x) (i32.const 3))) " +
          " ".join(f"(local.set $m{k} (i32.add (local.get $m{k}) (local.get $m{(k + 1) % 5})))" for k in range(5)) +
          " (local.set $x (i32.add (local.get $x) (i32.const 1))) (br $l)))" +
          ite("(local.get $a)", "(local.set $m7 (i32.add (local.get $m6) (local.get $m5)))", "(local.set $m7 (i32.sub (local.get $m4) (local.get $m3)))") +
          ite("(i32.and (local.get $a) (i32.const 2))", "(local.set $m6 (local.get $m1))", "(local.set $m5 (local.get $m2))") +
          "(drop (call $leaf (local.get $a)))" +
          "(local.set $x " + "".join(f"(i32.add (local.get $m{k}) " for k in range(8)) + "(i32.const 0)" + ")" * 8 + ")",
          loc="(local $x i32) (local $y i32) " + " ".join(f"(local $m{k} i32)" for k in range(8))),
        # not convertible
        f("div_arm", init + ite("(local.get $a)", "(local.set $x (i32.div_u (local.get $b) (local.get $c)))", "(local.set $x (i32.const 1))")),
        f("divs_arm", init + ite("(local.get $a)", "(local.set $x (i32.div_s (local.get $b) (local.get $c)))", "(local.set $x (i32.const 1))")),
        f("rem_arm", init + ite("(local.get $a)", "(local.set $x (i32.const 1))", "(local.set $x (i32.rem_s (local.get $b) (local.get $c)))")),
        f("load_arm", init + ite("(local.get $a)", "(local.set $x (i32.const 1))", "(local.set $x (i32.load (local.get $b)))")),
        f("rotl_var", init + ite("(local.get $a)", "(local.set $x (i32.rotl (local.get $b) (local.get $c)))", "(local.set $x (local.get $c))")),
        f("ctz_arm", init + ite("(local.get $a)", "(local.set $x (i32.ctz (local.get $b)))", "(local.set $x (local.get $c))")),
        f("ctz_armb", init + ite("(local.get $a)", "(local.set $x (i32.add (local.get $b) (local.get $c)))", "(local.set $x (i32.ctz (local.get $b)))")),
        f("rotl_varb", init + ite("(local.get $a)", "(local.set $x (i32.add (local.get $b) (local.get $c)))",
                                  "(local.set $x (i32.rotl (local.get $b) (local.get $c)))")),
        f("cmp_arm", init + ite("(local.get $a)", "(local.set $x (i32.lt_u (local.get $b) (local.get $c)))", "(local.set $x (local.get $c))")),
        f("tee_arm", init + ite("(local.get $a)", "(local.set $x (local.tee $y (local.get $b)))", "(local.set $x (local.get $c))")),
        f("call_arm", init + ite("(local.get $a)", "(local.set $x (call $leaf (local.get $b)))", "(local.set $x (local.get $c))")),
        f("nested_if", init + ite("(local.get $a)", ite("(local.get $b)", "(local.set $x (i32.const 1))", "(local.set $x (i32.const 2))"),
                                  "(local.set $x (i32.const 3))")),
        f("too_long", init + ite("(local.get $a)",
          "(local.set $x (i32.add (i32.add (i32.add (i32.add (local.get $b) (local.get $c)) (local.get $y)) (local.get $x)) (i32.const 9)))",
          "(local.set $x (local.get $c))")),
        f("then_br", "(block $o " + init + ite("(local.get $a)", "(local.set $x (i32.const 1)) (br $o)", "(local.set $x (i32.const 2))") + ")"),
        f("no_else", init + "(if (local.get $a) (then (local.set $x (i32.const 1))))"),
        f("unreachable_arm", init + ite("(i32.eq (local.get $a) (i32.const 77))", "(unreachable)", "(local.set $x (i32.const 2))")),
    ]
    wat = ("(module (memory 1)\n"
           '(func $leaf (param i32) (result i32) (i32.add (local.get 0) (i32.const 1)))\n' + "\n".join(fs) + ")")
    names = [x.split('"')[1] for x in fs]
    vecs = [[0, 5, 3], [1, 5, 3], [2, 0xFFFFFFFF, 31], [3, 0x80000000, 0], [7, 0xDEADBEEF, 0x13], [99, 12, 12],
            [100, 1 << 31, 1], [0xFFFFFFFF, 0, 0xFFFFFFFF], [0xFFFFFFFB, 7, 9], [10, 70000, 4], [77, 6, 6],
            [0xFFFFFFFD, 0x12345678, 65536],
            # the trapping arm is the one NOT taken: must not trap
            [0, 7, 0], [0, 0x80000000, 0xFFFFFFFF], [0, 0xFFFFFFFF, 0], [5, 0xFFFFFFF0, 0]]
    calls = [(n, v, None) for n in names for v in vecs]
    return wat, calls


def adv_notfuse():
    """x ^ -1 is mvn; g & (x ^ -1) and (x ^ -1) & g are one bic. Both widths, the all-ones constant
    on either side, look-alikes that must not trigger (an i64 xor with 0xFFFFFFFF, -2, 0x7FFFFFFF),
    g a local / constant / computed value / the local being written (fused local.set / tee, with a
    pending lazy read of it below), operand positions >= 8 (frame slots), memory-homed locals
    (non-leaf), inside if-converted arms, and an `and` or a local.get after the xor that is a join."""
    fs, calls = [], []
    V = {"i32": [0, 1, M32, 0x80000000, 0x7FFFFFFF, 0x12345678, 0xDEADBEEF, 0xF0F0F0F0],
         "i64": [0, 1, M64, 1 << 63, 0xFFFFFFFF, 0xFFFFFFFF00000000, 0x123456789ABCDEF0, 0xDEADBEEFCAFEBABE]}
    for T in ("i32", "i64"):
        o = f"({T}.const -1)"

        def L(n):
            return f"(local.get ${n})"

        def X(a, b):
            return f"({T}.xor {a} {b})"

        def A(a, b):
            return f"({T}.and {a} {b})"

        def C(v):
            return f"({T}.const {v})"

        def ite(c, t, e):
            return f"(if {c} (then {t}) (else {e}))"

        def deep(core):  # nine computed operands below the core: its operands sit in frame slots
            e = core
            for k in range(9):
                e = f"({T}.add ({T}.mul {L('b')} {C(k + 3)}) {e})"
            return e
        cond = L("a") if T == "i32" else f"(i64.ne {L('a')} (i64.const 0))"
        nx = X(L("a"), o)
        init = "(local.set $x (local.get $b)) (local.set $y (local.get $c)) "
        xy = f"({T}.add ({T}.mul {L('x')} {C(3)}) {L('y')})"
        allones = "0xFFFFFFFF" if T == "i32" else "0xFFFFFFFFFFFFFFFF"
        bodies = {
            "mvn_r": nx,
            "mvn_l": X(o, L("a")),
            "mvn_hex": X(L("a"), C(allones)),
            "not_m2": X(L("a"), C(-2)),
            "not_7f": X(L("a"), C(0x7FFFFFFF)),
            "not_lo32": X(L("a"), C("0xFFFFFFFF")),
            "not_lo32_and": A(X(L("a"), C("0xFFFFFFFF")), L("b")),
            "bic1_r": A(L("b"), nx),
            "bic1_l": A(L("b"), X(o, L("a"))),
            "bic2_r": A(nx, L("b")),
            "bic2_l": A(X(o, L("a")), L("b")),
            "bic2_c": A(nx, C(0x0F0F0F0F)),
            "bic2_cbig": A(nx, C(-0x0F0F0F10 if T == "i32" else 0x123456789ABCDEF0)),
            "bic_self": A(L("a"), nx),
            "bic1_expr": A(f"({T}.add {L('b')} {L('c')})", X(f"({T}.mul {L('a')} {L('c')})", o)),
            "bic2_expr": A(X(f"({T}.mul {L('a')} {L('c')})", o), L("b")),
            "near_miss": f"({T}.add {nx} {A(L('b'), L('c'))})",
            "set_g": f"(local.set $b {A(nx, L('b'))}) ({T}.add {L('b')} {L('a')})",
            "set_x": f"(local.set $a {A(L('b'), nx)}) ({T}.add {L('b')} {L('a')})",
            "set_mvn": f"(local.set $c {X(L('c'), o)}) ({T}.add {L('c')} {L('a')})",
            "tee_pend2": f"({T}.xor ({T}.sub {L('b')} (local.tee $b {A(nx, L('c'))})) ({T}.mul {L('b')} {C(3)}))",
            "tee_pend1": f"({T}.xor ({T}.sub {L('b')} (local.tee $b {A(L('c'), nx)})) ({T}.mul {L('b')} {C(3)}))",
            "tee_pendm": f"({T}.xor ({T}.sub {L('b')} (local.tee $b {X(L('b'), o)})) ({T}.mul {L('b')} {C(3)}))",
            "deep1": deep(A(f"({T}.mul {L('a')} {L('c')})", X(f"({T}.mul {L('a')} {L('b')})", o))),
            "deep2": deep(A(X(f"({T}.mul {L('a')} {L('b')})", o), L("c"))),
            "deepm": deep(X(f"({T}.mul {L('a')} {L('b')})", o)),
            "arm_bic2": init + ite(cond, f"(local.set $x {A(X(L('b'), o), L('c'))})", f"(local.set $x {X(L('c'), o)})") + xy,
            "arm_bic1": init + ite(cond, f"(local.set $x {A(L('c'), X(L('b'), o))})", f"(local.set $x {A(L('b'), X(o, L('c')))})") + xy,
            "arm_two": init + ite(cond, f"(local.set $x {A(X(L('b'), o), L('y'))})", f"(local.set $y {A(L('x'), X(L('a'), o))})") + xy,
            "arm_mvn": init + ite(cond, f"(local.set $x {X(L('b'), o)})", f"(local.set $x {L('c')})") + xy,
            "join_and": A(L("c"), f"(block (result {T}) (drop (br_if 0 {C(9)} {cond})) {X(L('b'), o)})"),
            "join_get": A(f"(block (result {T}) (drop (br_if 0 {C(9)} {cond})) {X(L('b'), o)})", L("c")),
            "mem_home": (" ".join(f"(local.set $m{k} ({T}.add {L('b')} {C(k)}))" for k in range(8)) +
                         f" (local.set $x {C(0)}) (block $d (loop $l (br_if $d ({T}.ge_u {L('x')} {C(3)})) " +
                         " ".join(f"(local.set $m{k} ({T}.add {L(f'm{k}')} {L(f'm{(k + 1) % 5}')}))" for k in range(5)) +
                         f" (local.set $x ({T}.add {L('x')} {C(1)})) (br $l)))" +
                         f" (local.set $m5 {A(X(L('m7'), o), L('m6'))}) (local.set $m6 {A(L('m5'), X(L('m6'), o))})" +
                         f" (local.set $m7 {X(L('m7'), o)}) (drop (call $leaf (i32.const 1)))" +
                         "".join(f" ({T}.add {L(f'm{k}')}" for k in range(8)) + f" {L('c')}" + ")" * 8),
        }
        sig = f"(param $a {T}) (param $b {T}) (param $c {T}) (result i64)"
        loc = f"(local $x {T}) (local $y {T}) " + " ".join(f"(local $m{k} {T})" for k in range(8))
        v = V[T]
        vecs = [[v[i], v[(i + 3) % 8], v[(i + 5) % 8]] for i in range(8)] + [[0, v[2], v[2]], [v[2], 0, v[2]], [v[2], v[2], 0],
                                                                             [v[6], v[7], v[5]]]
        for name, body in bodies.items():
            r = body if T == "i64" else f"(i64.extend_i32_u {body})"
            if T == "i32" and body.startswith("(local.set") or body.startswith(init):
                r = (f"(i64.extend_i32_u (block (result i32) {body}))" if T == "i32" else f"(block (result i64) {body})")
            fs.append(f'(func (export "{T}_{name}") {sig} {loc} {r})')
            calls += [(f"{T}_{name}", vv, None) for vv in vecs]
    wat = ("(module (memory 1)\n"
           '(func $leaf (param i32) (result i32) (i32.add (local.get 0) (i32.const 1)))\n' + "\n".join(fs) + ")")
    return wat, calls


def adv_fastpaths():
    """Check the optimized forms and nearby shapes that must stay checked."""
    fs, calls = [], []

    def case(name, params, result, body, vectors):
        fs.append(f'(func (export "{name}") (param {params}) (result {result}) {body})')
        calls.extend((name, args, status) for args, status in vectors)

    for width in (32, 64):
        ty = f"i{width}"
        mask = (1 << width) - 1
        vs = [([a, b, c], "ok") for a, b, c in
              [(0, 0, 0), (1, 31, 58), (mask, 17, 7), (mask - 1, mask, mask), (42, 42, 32)]]
        args = f"{ty} {ty} {ty}"
        expr = f"({ty}.mul (local.get 1) (local.get 2))"
        for k, body in enumerate((f"(local.get 0) {expr}", f"{expr} (local.get 0)")):
            case(f"madd{width}_{k}", args, ty, f"{body} {ty}.add", vs)
        for shift in ("shl", "shr_u", "shr_s", "rotl", "rotr"):
            for amt in (0, width - 1, width + 5):
                expr = f"({ty}.{shift} (local.get 1) ({ty}.const {amt}))"
                case(f"{shift}{width}_{amt}", args, ty,
                     f"(local.get 0) {expr} {ty}.xor (local.tee 0)", vs)
        for join in ("and", "or"):
            for cmp in (7, 58):
                test = (f"(local.get 0) (local.get 1) {ty}.eq (local.get 2) ({ty}.const {cmp}) "
                        f"{ty}.eq i32.{join} (local.get 1) ({ty}.const 17) {ty}.eq i32.or")
                case(f"{join}{width}_{cmp}", args, "i32", test, vs)
                case(f"branch{join}{width}_{cmp}", args, "i32",
                     f"{test} if (result i32) i32.const 3 else i32.const 5 end", vs)
        for k, v in enumerate((0, mask, mask - 3, 0x5555555555555555 & mask, 0xFF00FF00FF00FF00 & mask,
                               0xF00000000000000F & mask, 0x3CC3, 0x12345678, 1 << (width - 1))):
            for op in ("and", "or", "xor"):
                case(f"mask{width}_{k}_{op}", args, ty, f"({ty}.{op} ({ty}.const {v}) (local.get 0))", vs)

    for off in (0, 5, 0xFFFFFFFF):
        body = f"""(block $out (loop $l
            (br_if $out (i32.ge_u (local.get 0) (local.get 1)))
            (i32.store offset={off} (local.get 0) (i32.const 37))
            (local.set 0 (i32.add (local.get 0) (local.get 2))) (br $l)))
            (local.get 0)"""
        vecs = [([7, 7, 0], "ok"), ([M32, 0, 1], "ok"), ([10, 17, 3], 4 if off == M32 else 0)]
        if off != M32:
            vecs.extend([([65532 - off, 65533 - off, 1], "ok"),
                         ([65531 - off, 65534 - off, 1], 4), ([5, 7, M32 - 2], "ok")])
        case(f"loop{off}", "i32 i32 i32", "i32", body, vecs)
    # Hit all four group tails, a cold checked loop after partial writes,
    # an equal index/step (not invariant), and a stride that wraps.
    for step, arg in (("(local.get 2)", "stride"), ("(i32.const 2)", "fixed"), ("(local.get 0)", "double")):
        vecs = [([1, n, 3], "ok") for n in range(1, 30)]
        if arg == "stride":
            vecs += [([65529, 65537, 1], 4), ([5, 7, M32 - 2], "ok"), ([10, 15, 1 << 31], "ok")]
        case(arg, "i32 i32 i32", "i32", f"""(block $out (loop $l
             (br_if $out (i32.ge_u (local.get 0) (local.get 1)))
             (i32.store8 (local.get 0) (i32.const 23))
             (local.set 0 (i32.add (local.get 0) {step})) (br $l))) (local.get 0)""", vecs)
    # Ineligible early write to the index and a computed address in an otherwise eligible body.
    for k, access in enumerate(("(local.set 0 (i32.const 65536)) (i32.store8 (local.get 0) (i32.const 1))",
                                "(i32.store8 (i32.add (local.get 0) (i32.const 65536)) (i32.const 1))")):
        case(f"check{k}", "i32 i32", "i32", f"""(block $out (loop $l
             (br_if $out (i32.ge_u (local.get 0) (local.get 1))) {access}
             (local.set 0 (i32.add (local.get 0) (i32.const 1))) (br $l))) (local.get 0)""",
             [([0, 2], 4), ([5, 1], "ok")])
    # Keep indices and bounds live across redundant checks and stores. A
    # write to either operand must invalidate the corresponding inequality.
    case("ranges", "i32 i32", "i32", """
         local.get 0 i32.const 0 i32.lt_s local.get 0 i32.const 10 i32.ge_s i32.or if unreachable end
         i32.const 0 local.get 0 i32.gt_s local.get 0 i32.const 11 i32.ge_s i32.or if unreachable end
         local.get 0 local.get 1 i32.ge_u if unreachable end
         i32.const 0 local.get 0 i32.store
         local.get 0 local.get 1 i32.ge_u if unreachable end
         local.get 1 i32.const 1 i32.sub local.set 1
         local.get 0 local.get 1 i32.ge_u if unreachable end
         local.get 0 i32.const 1 i32.add local.set 0
         local.get 0 i32.const 10 i32.ge_u if unreachable end local.get 0""",
         [([0, 2], 0), ([8, 10], 0), ([9, 50], 1), ([5, 6], 1), ([M32, M32], 1)])
    case("negative_length", "i32 i32", "i32", """
         local.get 0 i32.const 0 i32.lt_s local.get 0 local.get 1 i32.ge_s i32.or
         if unreachable end local.get 0""", [([0, M32], 1), ([0, 1], 0)])
    case("signed_pair", "i32 i32 i32", "i32", """
         local.get 0 local.get 1 i32.ge_u if unreachable end
         local.get 0 i32.const 0 i32.lt_s local.get 0 local.get 1 i32.ge_s i32.or if unreachable end
         i32.const 0 local.get 0 i32.gt_s local.get 0 local.get 1 i32.ge_s i32.or if unreachable end
         local.get 2 local.set 1
         local.get 0 i32.const 0 i32.lt_s local.get 0 local.get 1 i32.ge_s i32.or if unreachable end
         local.get 0""", [([0, M32, 1], 1), ([0, 2, M32], 1), ([1, 2, 2], 0), ([1, 2, 1], 1)])
    # Odd exit skips the last re-tee and the latch. Return both live values.
    for factor in (2, 4):
        stmt = "local.get 0 local.get 1 i32.add local.tee 2 "
        update = "local.get 2 f64.load f64.const 1.25 f64.add f64.store "
        body = stmt + update
        if factor == 2:
            body += "local.get 1 i32.const 192 i32.eq br_if 1 "
        body += ("local.get 2 i32.const 8 i32.add local.tee 2 " + update) * (factor - 1)
        limit = 200 if factor == 2 else 192
        case(f"retee{factor}", "i32 i32", "i32 i32", f"""(local i32)
             block loop {body} local.get 1 i32.const {factor * 8} i32.add local.tee 1
             i32.const {limit} i32.ne br_if 0 end end local.get 1 local.get 2""",
             [([128, 0], 0), ([3, 160], 0), ([65500, 0], 4), ([M32 - 31, 32], 0)])
    case("mid_only", "i32 i32", "i32 i32", """(local i32)
         block loop
           local.get 0 local.get 1 i32.add local.tee 2 local.get 2 f64.load f64.const 1 f64.add f64.store
           local.get 1 i32.const 192 i32.eq br_if 1
           local.get 2 i32.const 8 i32.add local.tee 2 local.get 2 f64.load f64.const 1 f64.add f64.store
           local.get 1 i32.const 16 i32.add local.set 1 br 0
         end end local.get 1 local.get 2""", [([0, 0], 0), ([1, 192], 0), ([65500, 0], 4)])
    quad = " ".join(f"local.get 0 local.get 0 f64.load offset={k*8} f64.const 1 f64.add f64.store offset={k*8}"
                    for k in range(4))
    case("separate_counter", "i32 i32 i32", "i32 i32", f"""loop {quad}
         local.get 0 i32.const 32 i32.add local.set 0
         local.get 2 local.get 1 i32.const 4 i32.add local.tee 1 i32.ne br_if 0
         end local.get 0 local.get 1""", [([3, 0, 12], 0), ([65504, 4, 8], 0), ([65504, 0, 8], 4)])
    for ty, w in (("f32", 4), ("f64", 8)):
        # Cancellation distinguishes a sequential sum from independent lane sums.
        init = " ".join(f"i32.const {i*w} {ty}.const {v} {ty}.store"
                        for i, v in enumerate(["1e20", "1", "-1e20", "3"] * 8))
        case("two_" + ty, "i32 i32 i32", ty, f"""(local i32) (local {ty}) {init}
             loop
               local.get 0 local.get 3 {ty}.load {ty}.const 2 {ty}.mul
               local.get 0 {ty}.load offset=3 {ty}.add local.tee 4 {ty}.store offset=3
               local.get 1 local.get 1 {ty}.load local.get 3 {ty}.load {ty}.add {ty}.store
               local.get 3 i32.const {w} i32.add local.tee 3 local.get 2 i32.ne br_if 0
             end local.get 4""",
             [([509, 520, w*n], 0) for n in (1, 8, 17, 29)] +
             [([509, 513, 96], 0), ([0, 520, 96], 0), ([509, 95, 96], 0),
              ([509, 65535, 96], 4), ([M32, 520, 96], 4)])
        triple = " ".join(f"local.get 0 local.get 1 {ty}.load offset={k*w} "
                          f"local.get 0 {ty}.load {ty}.add {ty}.store" for k in range(3))
        case("triple_" + ty, "i32", ty, f"""(local i32) {init}
             loop {triple} local.get 1 i32.const {3*w} i32.add local.tee 1 i32.const {27*w} i32.ne br_if 0
             end local.get 0 {ty}.load""", [([512], 0), ([13], 0), ([65535], 4)])
        steps = " ".join(f"local.get 0 local.get 2 local.get 1 {ty}.load offset={k*w} "
                         f"{ty}.add local.tee 2 {ty}.store" for k in range(4))
        case("carried_" + ty, "i32", ty, f"""(local i32) (local {ty}) {init}
             {ty}.const 9 local.set 2 loop {steps}
             local.get 1 i32.const {4*w} i32.add local.tee 1 i32.const {28*w} i32.ne br_if 0
             end local.get 2""", [([512], 0), ([13], 0), ([65535], 4)])
    # A negative pivot changes during the store. Every subsequent lane must
    # observe the new value, including when the pivot is the first element.
    for cmp in ("lt_s", "le_s", "gt_s", "ge_s", "lt_u", "le_u", "gt_u", "ge_u"):
        for reverse in (False, True):
            x, y = (4, 3) if reverse else (3, 4)
            lanes = " ".join(f"""local.get 2 local.get 2 i32.load offset={off} local.tee 3
                local.get 0 i32.load local.get 2 i32.load offset={512+off} i32.add local.tee 4
                local.get {x} local.get {y} i32.{cmp} select i32.store offset={off}"""
                for off in (0, 4))
            case(f"pivot_{cmp}_{int(reverse)}", "i32 i32", "i32", f"""(local i32 i32 i32)
                 i32.const 252 i32.const 0 i32.const 256 memory.fill
                 i32.const 768 i32.const 255 i32.const 256 memory.fill
                 i32.const 256 i32.const -2147483648 i32.store
                 i32.const 260 i32.const 2147483647 i32.store
                 i32.const 256 local.set 2
                 block loop local.get 2 local.get 1 i32.ge_u br_if 1
                   {lanes} local.get 2 i32.const 8 i32.add local.set 2 br 0
                 end end i32.const 452 i32.load""",
                 [([ptr, 456], 0) for ptr in (252, 255, 256, 260, 288, 316, 320, 324,
                                              325, 384, 452, 455, 456)] +
                 [([65535, 256], 0), ([65535, 456], 4)])
    # The second comparison intentionally reads lane zero's value. A match
    # based only on the positions of local.get would miscompile this loop.
    case("select_stale_lane", "i32", "i32", """(local i32 i32)
         i32.const 0 i32.const 0 i32.const 96 memory.fill
         i32.const 92 i32.const 17 i32.store
         loop
           local.get 0 local.get 0 i32.load local.tee 1 i32.const 5
           local.get 1 i32.const 5 i32.lt_s select i32.store
           local.get 0 local.get 0 i32.load offset=4 local.tee 2 i32.const 5
           local.get 1 i32.const 5 i32.lt_s select i32.store offset=4
           local.get 0 i32.const 8 i32.add local.tee 0 i32.const 96 i32.ne br_if 0
         end i32.const 92 i32.load""", [([0], 0)])
    # A repeated expression is eligible. A different comparison operand
    # or a tee read after the loop must retain scalar semantics.
    for name, rhs, result in (("direct", "local.get 0 i32.load offset=512", "i32.const 92 i32.load"),
                              ("mismatch", "i32.const 3", "i32.const 92 i32.load"),
                              ("live", "local.get 0 i32.load offset=512", "local.get 1")):
        case("select_" + name, "i32", "i32", f"""(local i32)
             i32.const 0 i32.const 7 i32.const 96 memory.fill
             i32.const 512 i32.const 9 i32.const 96 memory.fill
             loop local.get 0 local.get 0 i32.load {'local.tee 1' if name == 'live' else ''}
               local.get 0 i32.load offset=512 local.get 0 i32.load {rhs} i32.lt_s select i32.store
               local.get 0 i32.const 4 i32.add local.tee 0 i32.const 96 i32.ne br_if 0
             end {result}""", [([0], 0)])

    for ty, w in (("f32", 4), ("f64", 8)):
        init = " ".join(f"i32.const {k*w} {ty}.const {v} {ty}.store "
                        f"i32.const {512+k*w} {ty}.const 1 {ty}.store"
                        for k, v in enumerate(["1e20", "1", "-1e20", "3"] * 7))
        for unroll in (1, 2, 4):
            for reverse in (False, True):
                lanes = []
                for j in range(unroll):
                    off = j * w
                    a = f"local.get 3 {ty}.load offset={off}"
                    update = (f"local.get 0 local.get 3 i32.add local.get 0 local.get 3 i32.add "
                              f"{ty}.load offset={off} local.get 2 {ty}.load {a} {ty}.mul "
                              f"{ty}.add {ty}.store offset={off}")
                    dot = (f"local.get 1 local.get 1 {ty}.load {a} local.get 3 "
                           f"{ty}.load offset={512+off} {ty}.mul {ty}.add {ty}.store")
                    lanes.extend((dot, update) if reverse else (update, dot))
                case(f"mixed_{ty}_{unroll}_{int(reverse)}", "i32 i32 i32", ty, f"""(local i32)
                     {init} i32.const 1024 i32.const 0 i32.const 512 memory.fill
                     i32.const 1536 {ty}.const 2 {ty}.store
                     loop {' '.join(lanes)}
                       local.get 3 i32.const {w*unroll} i32.add local.tee 3 i32.const {28*w} i32.ne br_if 0
                     end local.get 1 {ty}.load""",
                     [([dst, acc, inv], 0) for dst, acc, inv in (
                         (1024, 1408, 1536), (0, 1408, 1536), (w, 1408, 1536),
                         (1024, 1025, 1536), (1024, 1, 1536), (1024, 513, 1536),
                         (1024, 1537, 1536), (1024, 1408, 1032))] +
                     [([65520, 1408, 1536], 4), ([1024, 65535, 1536], 4),
                      ([1024, 1408, 65535], 4)])

        # Change the pivot, then consume the refreshed scalar in both tiers
        # and in a final partial vector. A partial overlap must stay scalar.
        case("split_" + ty, "i32 i32", ty, f"""
             i32.const 0 i32.const 0 i32.const 512 memory.fill
             loop local.get 1 local.get 0 {ty}.load {ty}.const 1 {ty}.add {ty}.store
               local.get 1 i32.const {w} i32.add local.tee 1 i32.const {64+43*w} i32.ne br_if 0
             end i32.const {64+42*w} {ty}.load""",
             [([ptr, 64], 0) for ptr in (64-w, 63, 64, 64+w, 128, 129, 64+42*w, 64+43*w)])

    # Seven streams from one base, a retained center and live FP homes.
    for unroll in (2, 4):
        lanes = []
        for j in range(unroll):
            center = 3 if unroll == 2 else 12 + j

            def point(off):
                return f"local.get 0 local.get 2 i32.add f64.load offset={off + 8*j}"
            lanes.append(f"""local.get 1 local.get 2 i32.add
                {point(912)} local.tee {center} {point(112)} {point(1712)} f64.add
                local.get {center} local.get {center} f64.add f64.sub f64.const 0.125 f64.mul f64.add
                {point(992)} {point(832)} f64.add local.get {center} local.get {center} f64.add f64.sub
                f64.const 0.125 f64.mul f64.add
                {point(904)} {point(920)} f64.add local.get {center} local.get {center} f64.add f64.sub
                f64.const 0.125 f64.mul f64.add f64.store offset={8*j}""")
        case(f"stencil_{unroll}", "i32 i32", "f64", f"""(local i32) (local {'f64 ' * 13})
             i32.const 0 i32.const 0 i32.const 2048 memory.fill
             i32.const 912 f64.const 8 f64.store i32.const 112 f64.const 4 f64.store
             {' '.join(f'i32.const 912 f64.load local.set {k}' for k in range(4, 12))}
             loop {' '.join(lanes)}
               local.get 2 i32.const {8*unroll} i32.add local.tee 2 i32.const 224 i32.ne br_if 0
             end local.get 1 f64.load {' '.join(f'local.get {k} f64.add' for k in range(4, 12))}""",
             [([0, 4096], 0), ([0, 920], 0), ([0, 65520], 4), ([63800, 4096], 4)])
    case("signed_tail", "i32 i32", "f64", """(local f64)
         loop local.get 2 f64.const 1.25 f64.add local.set 2
         local.get 0 i32.const 1 i32.add local.tee 0 local.get 1 i32.lt_s br_if 0 end local.get 2""",
         [([M32 - 9, 5], 0), ([5, 6], 0), ([0x7fffffee, 0x7fffffff], 0)])
    case("stride_wrap", "i32 i32", "i32", """(local i32)
         loop local.get 2 local.get 0 i32.xor local.set 2
         local.get 0 i32.const 3 i32.add local.tee 0 local.get 1 i32.ne br_if 0 end local.get 2""",
         [([0, 30], 0), ([M32 - 5, 24], 0)])
    for ty in ("i32", "i64"):
        # Overlap all live intervals and leave an old local.get pending across
        # each update. Include bit 31 in initial values and oversized rotates.
        body = [f"(local {' '.join([ty] * 24)})"]
        body += [f"{ty}.const -2147483648 local.set {i}" for i in range(1, 25)]
        body.append("local.get 0")
        for i in range(1, 25):
            body += [f"local.get {i} local.get {i} local.get 0 {ty}.add local.set {i}",
                     f"local.get {i} {ty}.const {i + 61} {ty}.rotr local.set {i}",
                     f"local.get {i} {ty}.const {i} {ty}.xor local.set {i}",
                     f"local.get {i} {ty}.xor {ty}.add"]
        case("rmw_" + ty, ty, ty, " ".join(body), [([0], 0), ([M32], 0), ([0x76543210], 0)])
    # Keep four unrelated parameters live to force stack-resident stream
    # bases, invariant load and bound. Exercise tails, aliasing and OOB.
    pressure = "".join(f"local.get {i} drop " * 14 for i in range(4))
    case("spilled_streams", " ".join(["i32"] * 14), "i32", f"""(local i32)
         {pressure}
         i32.const 512 f64.const 2.5 f64.store
         i32.const 0 i32.const 55 i32.const 256 memory.fill
         loop
           local.get 10 local.get 14 i32.add
           local.get 11 local.get 14 i32.add f64.load
           local.get 12 f64.load f64.mul f64.const 1 f64.add f64.store
           local.get 14 i32.const 8 i32.add local.tee 14 local.get 13 i32.lt_u br_if 0
         end {pressure} local.get 14""",
         [(list(range(10)) + [dst, src, scalar, limit], status)
          for dst, src, scalar, limit, status in (
              (1024, 0, 512, 96, 0), (1024, 0, 512, 88, 0), (1024, 0, 512, 95, 0),
              (8, 0, 512, 64, 0), (512, 0, 512, 64, 0), (65512, 0, 512, 64, 4),
              (1024, 65512, 512, 64, 4), (1024, 0, 65532, 64, 4))])
    # Keep eight integer locals live across a real call with a deep prefix.
    # Exercise CL, implicit RDX, and register/stack moves at widths 3 through 6.
    fs.append('(func $slow (param i32) (result i32) ' + 'nop ' * 100 + 'local.get 0)')
    for width in range(3, 7):
        init = " ".join(f"(local.set {k} (i32.add (local.get 0) (i32.const {k})))"
                        for k in range(width, 8))
        prefix = " ".join(f"(i32.rotl (local.get {k}) (local.get 1))" for k in range(8))
        suffix = " ".join(f"local.get {k} i32.xor" for k in range(8))
        body = (f"(local {' '.join(['i32'] * (8 - width))}) {init} {prefix} "
                "(call $slow (i32.div_u (local.get 7) (local.get 2))) " + "i32.add " * 8 + suffix)
        case(f"pressure{width}", " ".join(["i32"] * width), "i32", body,
             [([v, 13, 3, 47, 17, 23][:width], "ok") for v in (0, 91, M32)])
    # A nested panic may return or trap first. Its store must happen in both cases.
    fs.append("""(func $panic (param i32) (result i32)
        (i32.store (i32.const 0) (local.get 0))
        (i32.div_u (i32.const 1) (local.get 0)))
      (func $checked (param i32) (result i32)
        (if (i32.lt_u (local.get 0) (i32.const 2))
          (then local.get 0 call $panic drop unreachable))
        local.get 0)
      (func $twice (param i32) (result i32)
        local.get 0 call $checked local.get 0 call $checked i32.add)""")
    case("panic_chain", "i32", "i32", "local.get 0 call $twice", [([0], 2), ([1], 1), ([2], 0)])
    # More pending values than spare saved registers, followed by another call.
    pending = " ".join(f"(i32.add (local.get 0) (i32.const {i}))" for i in range(10))
    case("spills", "i32", "i32", pending + " (call $inc (local.get 0)) (call $inc) " + "i32.add " * 10,
         [([v], "ok") for v in (0, 1, M32)])
    fs.append("""(func $down (export "down") (param i32 i32) (result i32)
        (if (result i32) (i32.lt_u (local.get 0) (i32.const 1))
          (then (local.get 1))
          (else (i32.add (i32.const 1) (call $down (i32.sub (local.get 0) (i32.const 1)) (local.get 1))))))""")
    calls.extend(("down", [n, 11], 6 if n > DEPTH_CAP else 0) for n in (0, 1, 255, 256, 257, *DEPTHS))
    return ('(module (memory 1) (func $inc (param i32) (result i32) (i32.add (local.get 0) (i32.const 1)))\n'
            + "\n".join(fs) + ")"), calls


def adv_arm64_abi():
    # Direct, indirect and interpreter fallback paths all use the same
    # interleaved signature. Expose every argument in a distinct memory slot.
    types = ["f32", "i64", "f64", "i32"] * 8
    params = " ".join(types)
    args = " ".join(f"({ty}.const {i + 1})" for i, ty in enumerate(types))
    stores = "\n".join(f"({ty}.store (i32.const {8*i}) (local.get {i}))" for i, ty in enumerate(types))
    deep = "i32.const 0 " * 260 + "drop " * 260
    fs = [f"""(type $mixed (func (param {params}) (result f64 i32 f32 i64)))
      (memory 1 3) (table 1 funcref) (elem (i32.const 0) $native)
      (func $native (type $mixed) {stores} local.get 30 local.get 7 local.get 16 local.get 1)
      (func $slow (type $mixed) {deep} {stores} local.get 30 local.get 7 local.get 16 local.get 1)
      (func (export "direct") (result f64 i32 f32 i64) (call $native {args}))
      (func (export "indirect") (result f64 i32 f32 i64)
        (call_indirect (type $mixed) {args} (i32.const 0)))
      (func (export "fallback") (result f64 i32 f32 i64) (call $slow {args}))
      (func (export "host") (param f64 i32 f32 i64) (result i64 f32 i32 f64)
        local.get 3 local.get 2 local.get 1 local.get 0)
      (func $inner (param f64 i32) (result f64)
        (f64.add (local.get 0) (f64.convert_i32_u (local.get 1))))
      (func $outer (param f64 i32) (result f64)
        (f64.add (local.get 0) (call $inner (local.get 0) (local.get 1))))
      (func (export "nested") (param f64 i32) (result f64)
        (f64.sub (local.get 0) (call $outer (local.get 0) (local.get 1))))
      (func $grow (param i32) (result i32)
        (i32.add (memory.grow (local.get 0)) (memory.size)))
      (func (export "growth") (param i32) (result i32)
        (i32.add (local.get 0) (call $grow (local.get 0))))
      (func $loop (param i32) (result i32) (local i32)
        (loop $again
          (local.set 1 (i32.add (local.get 1) (local.get 0)))
          (br_if $again (local.tee 0 (i32.sub (local.get 0) (i32.const 1)))))
        local.get 1)
      (func (export "loop") (param i32) (result i32)
        (i32.add (local.get 0) (call $loop (local.get 0))))
      (func (export "flags") (param i32 i32) (result i32 i32 i32 i32)
        (select (i32.const 1) (i32.const 2) (i32.and (local.get 0) (i32.lt_u (local.get 1) (i32.const 3))))
        (select (i32.const 3) (i32.const 4) (i32.or (local.get 0) (i32.gt_s (local.get 1) (i32.const 0))))
        (i32.eqz (i32.and (local.get 0) (local.get 1)))
        (i32.eqz (i32.and (local.get 0) (i32.const 255))))"""]
    calls = [(name, [], 0) for name in ("direct", "indirect", "fallback")]
    calls += [("host", [0x8000000000000000, 9, 0x7fc00123, M64], 0),
              ("nested", [0x4008000000000000, 7], 0)]
    calls += [("growth", [n], 0) for n in (0, 1, 2, 3, M32)]
    calls += [("loop", [n], 0) for n in (1, 2, 29)]
    calls += [("flags", [x, y], 0) for x in (0, 1, 2, 256, M32) for y in (0, 2, 3, M32)]
    # As many frames of 1023 slots as fit leave exactly `rest` for the last leaf.
    frames, rest = divmod(VALUE_CAP, 1023)
    for extra in (0, 1):
        fs.append(f'(func $end{extra} (result i32) (local {"i32 " * (rest - 1 + extra)}) i32.const 9)')
        target = f"$end{extra}"
        for j in range(frames):
            name = f"$frame{extra}_{j}"
            export = f'(export "stack{extra}")' if j == frames - 1 else ""
            fs.append(f'(func {name} {export} (result i32) (local {"i32 " * 1023}) call {target})')
            target = name
        calls.append((f"stack{extra}", [], 7 if extra else 0))
    return "(module\n" + "\n".join(fs) + ")", calls


def adv_ir():
    # Keep the producer live across a call and exercise both signed and
    # unsigned extraction, including Wasm shift counts larger than the width.
    wat = """(module (memory 1 2)
      (func $inc (param i32) (result i32) local.get 0 i32.const 1 i32.add)
      (func (export "map") (param i32 i32) (result i32)
        loop $again
          local.get 0 local.get 0 f32.load f32.const 1.5 f32.mul f32.const 2 f32.add f32.store
          local.get 0 i32.const 4 i32.add local.tee 0 local.get 1 i32.lt_u br_if $again
        end i32.const 0 i32.load)
      (func $sum (export "sum") (param i32) (result i32)
        local.get 0 i32.const 2 i32.lt_u if local.get 0 return end
        local.get 0 local.get 0 i32.const 1 i32.sub call $sum i32.add)
      (func (export "combine") (param i32 i32 i32) (result i32)
        local.get 0 local.get 1 i32.mul local.get 2 call $inc i32.add
        local.get 0 i32.const 35 i32.shr_u i32.const 255 i32.and i32.xor
        local.get 1 i32.const 7 i32.shl i32.const 15 i32.shr_s i32.add
        local.get 2 i32.const -1 i32.xor i32.and
        local.get 1 i32.const 21 i32.rotl i32.or)
      (func (export "products") (param i32 i32 i32) (result i64)
        local.get 0 i64.extend_i32_s local.get 1 i64.extend_i32_s i64.mul
        local.get 1 i64.extend_i32_u local.get 2 i64.extend_i32_u i64.mul
        i64.xor local.get 2 i64.extend_i32_s i64.add)
      (func (export "extract") (param i32 i32 i32) (result i32)
        local.get 2 local.get 0 local.get 1 i32.mul i32.sub
        i32.const 7 i32.shl i32.const 15 i32.shr_s
        i32.const 0x12345678 i32.mul)
      (func (export "latches") (param i32 i32 i32) (result i32)
        block $end loop $again
          local.get 2 i32.eqz br_if $end
          local.get 2 i32.const -1 i32.add local.tee 2 i32.const 1 i32.and
          if
            local.get 0 local.set 1
            local.get 0 i32.const 4 i32.add local.set 0
            br $again
          end
          local.get 1 i32.const 3 i32.add local.set 1
          local.get 0 i32.const 4 i32.add local.set 0
          br $again
        end end
        local.get 0 local.get 1 i32.xor)
      (func (export "branches") (param i32 i32 i32) (result i32)
        local.get 0 local.get 1 i32.lt_u
        if (result i32)
          local.get 0 local.get 1 i32.lt_u
          if (result i32) local.get 2 else unreachable end
        else
          local.get 0 local.get 1 i32.lt_u
          if (result i32) unreachable else local.get 1 end
        end)
      (func (export "bulk") (param i32 i32 i32) (result i32)
        i32.const 1 memory.grow
        local.get 1 i32.const 42 i32.store
        local.get 1 local.get 0 local.get 2 memory.fill
        local.get 0 local.get 1 local.get 2 memory.copy
        local.get 1 i32.load i32.add)
      (func (export "cold") (param i32 i32 i32) (result i32)
        local.get 0 i32.const 128 i32.and
        if
          local.get 2 call $inc drop
          i32.const 0 local.get 1 i32.store
          unreachable
        end
        local.get 1 local.get 2 i32.add))"""
    vectors = ([0, M32, 7], [M32, 0, M32], [128, 65535, 1], [57, 57, 4],
               [1 << 31, 1 << 30, 0x12345678])
    calls = [(name, args, "ok") for name in ("combine", "products", "branches", "extract") for args in vectors]
    calls.extend(("map", [0, n], "ok") for n in (4, 16, 64, 68))
    calls.extend(("sum", [n], "ok") for n in (0, 1, 100))
    calls.extend(("latches", [M32 - 5, 43, n], "ok") for n in range(12))
    calls.extend(("cold", args, "trap" if args[0] & 128 else "ok") for args in vectors)
    calls.extend(("bulk", args, status) for args, status in
                 (([6, 8, 8], "ok"), ([65536, 2, 4], "ok"), ([131070, 2, 4], 4), ([0, 131068, 5], 4)))
    return wat, calls


def adv_ir_frames():
    wat = """(module
      (memory 1)
      (global $g (mut i32) (i32.const 0))
      (type $unary (func (param i32) (result i32)))
      (table 2 funcref)
      (elem (i32.const 0) $change)
      (func $change (type $unary)
        local.get 0 global.set $g local.get 0 i32.const 9 i32.add)
      (func $helpers (param i32 i32) (result i32)
        i32.const 1 memory.grow
        i32.const 0 local.get 1 i32.const 8 memory.fill
        i32.const 65536 i32.const 0 i32.const 8 memory.copy
        i32.const 65536 i32.load local.get 0 call_indirect (type $unary) i32.xor)
      (func (export "helpers") (param i32 i32) (result i32)
        global.get $g local.get 0 local.get 1 call $helpers i32.add global.get $g i32.xor)
      (func $inner (param i32) (result i32 i32) (local i32)
        local.get 0 i32.eqz if i32.const 13 i32.const 7 return end
        block $exit loop $head
          local.get 0 i32.eqz br_if $exit
          local.get 1 local.get 0 i32.add local.set 1
          local.get 0 i32.const 1 i32.sub local.set 0
          br $head
        end end
        local.get 1 global.set $g
        local.get 1 i32.const 3)
      (func $middle (param i32) (result i32)
        i32.const 11 local.get 0 call $inner i32.mul i32.add)
      (func $outer (param i32) (result i32)
        i32.const 27 local.get 0 call $middle i32.xor)
      (func (export "frames") (param i32) (result i32) (local i32)
        global.get $g local.set 1 local.get 1 local.get 0 call $outer i32.add global.get $g i32.add)
      (func $recur (export "recur") (param i32 i32) (result i32)
        local.get 0 i32.eqz if local.get 1 return end
        local.get 0 i32.const 1 i32.sub local.get 1 i32.const 3 i32.add call $recur)
      (func (export "shuffle") (param i32 f64 f64) (result f64 f64) (local f64)
        loop $head
          local.get 1 local.set 3 local.get 2 local.set 1 local.get 3 local.set 2
          local.get 0 i32.const 1 i32.sub local.tee 0 br_if $head
        end local.get 1 local.get 2)
      (func (export "pair") (param i32 i32 i32) (result i32)
        local.get 0 local.get 1 i32.store
        local.get 0 local.get 2 i32.store offset=4
        local.get 0 i32.load offset=4 local.get 0 i32.load i32.sub)
      (func (export "loadpair") (param i32 i32 i32) (result i32)
        i32.const 0 local.get 1 i32.store i32.const 4 local.get 2 i32.store
        local.get 0 i32.load offset=4 local.get 0 i32.load i32.sub
        local.get 0 i32.load offset=8 i32.add)
      (func (export "rotate") (param i32 i32) (result i32)
        block $out loop $again
          local.get 0 i32.eqz br_if $out
          local.get 1 i32.const 3 i32.mul local.get 0 i32.add local.set 1
          local.get 0 i32.const 1 i32.sub local.set 0 br $again
        end end local.get 1)
      (func $switch (param i32) (result i32)
        block block block block block block
          local.get 0 br_table 0 1 2 3 4 5
        end i32.const 11 return end i32.const 22 return end i32.const 33 return
        end i32.const 44 return end i32.const 55 return end i32.const 66)
      (func (export "tables") (param i32) (result i32) (local i32)
        local.get 0 call $switch local.tee 1
        block block block block
          local.get 0 br_table 0 1 2 3
        end i32.const 10 return end i32.const 20 return end i32.const 30 return end
        i32.const 40 i32.add))"""
    calls = [("frames", [n], "ok") for n in range(18)]
    calls.extend(("helpers", [i, x], "ok" if i == 0 else "trap") for i in (0, 1, 2, M32) for x in (1, 255))
    calls.extend(("tables", [n], "ok") for n in (*range(8), M32))
    calls.extend(("recur", [n, 5], None) for n in (0, 1, *DEPTHS))
    calls.extend(("shuffle", [n, 0x8000000000000000, 0x7ff8000000000001], "ok") for n in range(1, 10))
    calls.extend(("rotate", [n, M32], "ok") for n in range(13))
    calls.extend(("loadpair", [n, 11, 19], "ok" if n <= 65524 else "trap") for n in (0, 3, 65524, 65525, 65529))
    calls.extend(("pair", [n, 11, 19], "ok" if n <= 65528 else "trap") for n in (0, 3, 65528, 65529))
    return wat, calls


def adv_ir_pressure():
    # Keep more than both callee-save pools live across ABI moves and helpers.
    n = 22
    init = []
    consume = []
    for k in range(n):
        init.append(f"local.get 1 i64.const {k+1} i64.add local.set {2+k}")
        init.append(f"local.get {2+k} f64.reinterpret_i64 local.set {2+n+k}")
        consume.append(f"i32.const {128+8*k} local.get {2+n+k} f64.store")
        consume.append(f"local.get {2+k} i64.add i64.const 7 i64.rotl")
        consume.append(f"local.get {2+n+k} i64.reinterpret_f64 i64.xor")
    wat = f"""(module
      (memory 2)
      (type $t (func (param i64 i64 i64 i64 i64 i64 i64 i64) (result i64 i64)))
      (table 1 funcref) (elem (i32.const 0) $f)
      (func $f (type $t) local.get 7 local.get 4 i64.xor local.get 5)
      (func $direct (type $t)
        {'local.get 0 drop '*115}
        local.get 6 local.get 3 i64.add local.get 2)
      (func (export "pressure") (param i32 i64) (result i64)
        (local {'i64 '*n} {'f64 '*n})
        {' '.join(init)}
        loop $head
          i32.const 32 i32.const 1 i32.const 16 memory.fill
          i32.const 64 i32.const 32 i32.const 16 memory.copy
          i32.const 0 memory.grow drop
          {' '.join(f'local.get {k}' for k in range(9,1,-1))}
          i32.const 0 call_indirect (type $t) drop
          {' '.join(f'local.get {k}' for k in range(16, 8, -1))}
          call $direct drop i64.add
          {' '.join(consume)} local.set 1
          local.get 0 i32.const 1 i32.sub local.tee 0 br_if $head
        end local.get 1)
      (func (export "indexed") (param i32 i64) (result i64) (local i32 i32 i32)
        i32.const 3 local.set 2
        loop $l
          local.get 3 local.get 4 local.set 3 local.set 4
          local.get 0 local.get 1 i64.store offset=65537
          local.get 0 local.get 0 f64.load offset=65537 f64.store offset=13
          local.get 2 i32.const 1 i32.sub local.tee 2 br_if $l
        end local.get 0 i64.load offset=13)
      (func (export "bounds") (param i32) (result i32 i32 i32)
        local.get 0 i32.const 0 i32.lt_s local.get 0 i32.const 31 i32.ge_s i32.or
        local.get 0 i32.const 0 i32.lt_s
        if (result i32) i32.const 1 else local.get 0 i32.const 31 i32.ge_s end
        local.get 0 i32.const 0 i32.lt_s local.get 0 i32.const -1 i32.ge_s i32.or))"""
    calls = [("pressure", [k, x], "ok") for k in (1, 3) for x in (0, M64, 0x7ff8000000000001)]
    calls.extend(("indexed", [i, 0x8000000000000000], "ok" if i <= 65527 else "trap")
                 for i in (0, 1, 65527, 65528, M32))
    calls.extend(("bounds", [i], "ok") for i in (0, 1, 30, 31, 32, M32, 1 << 31))
    return wat, calls


def adv_ir_edges():
    # The old counter survives on a sibling exit and on the latch exit.
    # A local read before a tee must also survive a nested inline call.
    wat = """(module
      (func $mix (param i32) (result i32)
        local.get 0 local.get 0 i32.const 5 i32.add local.tee 0 i32.xor)
      (func (export "old") (param i32 i32) (result i32) (local i32)
        block $out
          loop $again
            local.get 0 local.set 2
            local.get 0 local.get 1 i32.eq br_if $out
            local.get 0 i32.const 1 i32.sub local.tee 0 i32.const 2 i32.ne br_if $again
            local.get 2 i32.const 7 i32.mul local.set 2
          end
        end local.get 2)
      (func (export "join") (param i32 i32) (result i32) (local i32)
        loop $again
          local.get 1 local.get 1 i32.const 3 i32.add local.tee 1 call $mix i32.xor local.set 2
          local.get 0 i32.const 1 i32.and
          if
            local.get 2 i32.const 11 i32.add local.set 1
          else
            local.get 2 i32.const 23 i32.xor local.set 1
          end
          local.get 0 i32.const 1 i32.sub local.tee 0 br_if $again
        end local.get 1)
      (func (export "table") (param i32 i32) (result i32)
        block $done
          block $join
            block $other
              local.get 1 i32.const 13 i32.add local.set 1
              local.get 0 br_table $join $other $join $other
            end
            local.get 1 i32.const 17 i32.mul local.set 1
          end
          br $done
        end local.get 1))"""
    calls = [(name, [n, x], "ok") for name in ("old", "join", "table")
             for n in (3, 4, 9, 23) for x in (0, 3, 5, M32)]
    return wat, calls


def adv_call_pressure():
    # More than twelve declared locals keeps the native leaves out of the
    # inliner. Three distinct nonzero-offset bases exercise x15, x14, x13.
    funcs = [f"""(memory 1 2)
      (type $pair (func (result i32 f64)))
      (table 1 funcref) (elem (i32.const 0) $panic)
      (func $panic (type $pair) (local {"i32 " * 13})
        i32.const 8 i32.const 99 i32.store i32.const 12 f64.const 3.5)
      (func $grow (local {"i32 " * 13}) i32.const 1 memory.grow drop)
      (func $cache (param i32 i32 i32) (local {"i32 " * 10})
        i32.const 16
        local.get 0 i32.load offset=4
        local.get 1 i32.load offset=8 i32.add
        local.get 2 i32.load offset=12 i32.add i32.store)
      (func $map (local $i i32) (local $acc f64) (local {"i32 " * 11})
        (loop $again
          local.get $acc local.get $i f64.load offset=1024
          f64.const 1.125 f64.mul f64.add local.set $acc
          local.get $i i32.const 8 i32.add local.tee $i
          i32.const 136 i32.lt_u br_if $again)
        i32.const 32 local.get $acc f64.store)"""]
    calls = []
    # Keep more than nine GP and eight FP intervals across a helper, so
    # x29 and volatile homes must coexist. Observe every value separately.
    banks = ["i64"] * 17 + ["f64"] * 22
    decl = " ".join(f"(local $v{i} {ty})" for i, ty in enumerate(banks))
    init = " ".join(f"{ty}.const {i + 11} local.set $v{i}" for i, ty in enumerate(banks))
    update = " ".join(f"local.get $v{i} {ty}.const {i + 1} {ty}.add local.set $v{i}"
                      for i, ty in enumerate(banks))
    stores = " ".join(f"i32.const {1024 + 8*i} local.get $v{i} {ty}.store"
                      for i, ty in enumerate(banks))
    for name, body in (
        ("panic", "call $panic drop drop unreachable"),
        ("indirect", "i32.const 0 call_indirect (type $pair) drop drop unreachable"),
        ("grow", "i32.const 1 memory.grow drop"),
        ("nested", "call $grow"),
        ("banks", "i32.const 1024 i32.const 1040 i32.const 1056 call $cache call $map"),
    ):
        funcs.append(f"""(func (export "{name}") (param $when i32) (result i64 f64)
          (local $n i32) {decl}
          {init} i32.const 7 local.set $n
          (loop $hot
            {update}
            {stores}
            local.get $n local.get $when i32.eq if {body} end
            local.get $n i32.const 1 i32.sub local.tee $n br_if $hot)
          {stores}
          local.get $v9 local.get $v34)""")
        for when in (0, 1, 4, 7):
            calls.append((name, [when], int(bool(when) and name in ("panic", "indirect"))))
    # Two disjoint sets reuse the same physical homes. Each needs 16
    # volatile FP saves beyond d8..d15. The second grow hits the page limit.
    decl = " ".join(f"(local $f{i} f64)" for i in range(48))
    phases = []
    for base in (0, 24):
        regs = range(base, base + 24)
        init = " ".join(f"f64.const {i + 1}.25 local.set $f{i}" for i in regs)
        update = " ".join(f"local.get $f{i} f64.const 1.5 f64.mul local.set $f{i}" for i in regs)
        stores = " ".join(f"i32.const {i * 8} local.get $f{i} f64.store" for i in regs)
        phases.append(f"""{init} i32.const 3 local.set $n
          (loop $phase
            {update}
            local.get $n i32.const 2 i32.eq if
              i32.const {512 + base} i32.const 1 memory.grow i32.store
            end
            local.get $n i32.const 1 i32.sub local.tee $n br_if $phase)
          {stores}""")
    funcs.append(f'(func (export "phases") (local $n i32) {decl} {" ".join(phases)})')
    calls.append(("phases", [], 0))
    return "(module\n" + "\n".join(funcs) + ")", calls


def adv_pinned():
    # table.size forces the helper through the interpreter. The driver compares
    # every global word even when no result survives a trap.
    wat = """(module
      (import "test" "mutate" (func $host (param i32)))
      (global $g (mut i64) (i64.const 0x8877665544332211))
      (table 1 funcref) (memory 1)
      (func $write (param i64) local.get 0 global.set $g)
      (func $slow (param i32)
        table.size 0 drop global.get $g i64.const 123 i64.add global.set $g
        local.get 0 if unreachable end)
      (func (export "fallback") (param i32) (result i64 i64)
        global.get $g i64.const -7 global.set $g local.get 0 call $slow global.get $g)
      (func (export "callback") (param i32) (result i64 i64)
        global.get $g i64.const -11 global.set $g local.get 0 call $host global.get $g)
      (func (export "snapshot") (param i64) (result i64 i64 i64)
        global.get $g local.get 0 call $write global.get $g
        i64.const 999 global.set $g global.get $g)
      (func (export "pending") (result i64 i64)
        global.get $g global.get $g i64.const 8 i64.sub global.set $g global.get $g)
      (func (export "fault") i64.const -99 global.set $g i32.const 65536 i32.load drop)
      (func $rec (export "rec") (param i32) (result i64)
        global.get $g i64.const 13 i64.add global.set $g
        local.get 0 if (result i64)
          global.get $g local.get 0 i32.const 1 i32.sub call $rec i64.xor
        else global.get $g end))"""
    calls = [(name, [v], v) for name in ("callback", "fallback") for v in (0, 1)]
    calls += [("snapshot", [M64], 0), ("pending", [], 0), ("fault", [], 4)]
    calls += [("rec", [n], 6 if n > DEPTH_CAP else 0) for n in (0, 1, 2, 127, *DEPTHS)]
    return wat, calls


def adv_guarded_reloads():
    # Pin enough independent addresses across the call to force spills.
    # The two entries meet before an optional loop and take different
    # directions. Every original address is still live at the exit.
    count = 30
    decls = " ".join(f"(local $v{k} i32)" for k in range(count))
    init = " ".join(f"local.get $base i32.const {32*k} i32.add local.set $v{k}" for k in range(count))
    check = " ".join(f"i32.const {4*k} local.get $v{k} i32.store" for k in range(count))
    wat = f"""(module (memory 1)
      (type $effect (func (param i32)))
      (table 1 funcref) (elem (i32.const 0) $seed)
      (func $seed (type $effect) local.get 0 i64.const 0x98fedcfe76543210 i64.store)
      (func (export "guarded") (param $base i32) (param $n i32) (param $back i32) (result i32 i32)
        (local $idx i32) (local $delta i32) (local $stop i32) {decls}
        {init}
        local.get $v1 i32.const 0 call_indirect (type $effect)
        local.get $back if
          local.get $n local.set $idx i32.const -1 local.set $delta
        else
          local.get $n local.set $stop i32.const 1 local.set $delta
        end
        block $skip
          local.get $idx local.get $stop i32.eq br_if $skip
          loop $again
            local.get $v17 local.get $idx i32.add
            local.get $v1 local.get $idx i32.add i32.load8_u i32.store8
            local.get $idx local.get $delta i32.add local.tee $idx
            local.get $stop i32.ne br_if $again
          end
        end
        {check}
        local.get $idx local.get $v17))"""
    return wat, [("guarded", [base, n, back], "ok" if base < 65000 or n == 0 else "trap")
                 for base in (512, 2049, 65024) for n in (0, 1, 4, 7, 19) for back in (0, 1)]


def adv_register_bits():
    # Include both fills of shr_s, negative counts, and an observable
    # effect on each taken edge so this really reaches branch selection.
    funcs, calls = [], []
    for kind in ("s", "u"):
        name = "bit_" + kind
        funcs.append(f"""(func (export "{name}") (param i32 i32) (result i32)
              local.get 0 local.get 1 i32.shr_{kind} i32.const 1 i32.and
              if i32.const 12 local.get 0 i32.store
              else i32.const 12 local.get 1 i32.store end
              i32.const 12 i32.load)""")
        for x in (0, 1, 0x80000000, 0x55555555, M32):
            for n in (0, 1, 7, 8, 15, 16, 30, 31, 32, 65, M32):
                calls.append((name, [x, n], "ok"))
    return "(module (memory 1)" + "\n".join(funcs) + ")", calls


def adv_sign_extract():
    funcs, calls = [], []
    for bits in (32, 64):
        ty = f"i{bits}"
        for width in (8, 16, 32):
            if width >= bits:
                continue
            shift = bits - width
            name = f"extract_{bits}_{width}"
            funcs.append(f"""(func (export "{name}") (param {ty}) (result {ty} {ty})
              local.get 0 {ty}.const {shift + bits} {ty}.shl {ty}.const {shift} {ty}.shr_s
              local.get 0 {ty}.const {shift} {ty}.shl {ty}.const {shift - 1} {ty}.shr_s)""")
            for val in (0, 1, (1 << (width - 1)) - 1, 1 << (width - 1), 1 << width, (1 << bits) - 1):
                calls.append((name, [val], "ok"))
    for width in (8, 16):
        name = f"negative_{width}"
        funcs.append(f"""(func (export "{name}") (param i32) (result i32 i32)
          i32.const 8 local.get 0 i32.store
          i32.const 8 i32.load{width}_u i32.extend{width}_s i32.const 0 i32.lt_s
          local.get 0 i32.extend{width}_s i32.const 0 i32.ge_s)""")
        for val in (0, 127, 128, 255, 256, 32767, 32768, 65535, 65536, M32):
            calls.append((name, [val], "ok"))
    return "(module (memory 1)" + "\n".join(funcs) + ")", calls


def adv_forwarded_results():
    # Each active arm accumulates arguments from non-inlined calls.
    # Alternate arms and trap at the final indirect call after stores.
    decls = ["(memory 1)", "(table 2 funcref)", "(elem (i32.const 0) $feed $take)"]
    types = ["f32", "f64"] * 3
    params = " ".join(types)
    decls += ["(type $input (func (param i32) (result f32 f64)))",
              f"(type $output (func (param {params}) (result f64)))",
              """(func $feed (type $input)
                   i32.const 0 local.get 0 i32.store
                   local.get 0 f32.convert_i32_u local.get 0 f64.convert_i32_s)"""]
    adds = " ".join(f"local.get {k} {'f64.promote_f32' if t == 'f32' else ''} f64.add"
                    for k, t in enumerate(types))
    decls.append(f"(func $take (type $output) f64.const 0 {adds})")
    for n in range(1, 4):
        values = " ".join(f"local.get $x i32.const {k} i32.add i32.const 0 call_indirect (type $input)"
                          for k in range(n))
        pad = " ".join("f32.const 1.25 f64.const -4.5" for _ in range(3 - n))
        decls.append(f"""(func (export "forward{n}") (param $x i32) (param $which i32) (result f64)
          local.get $x if (result f64)
            {values} {pad} local.get $which call_indirect (type $output)
          else f64.const -0 end)""")
    calls = [(f"forward{n}", [x, idx], "ok" if idx == 1 or x == 0 else "trap")
             for n in (1, 2, 3) for x in (0, 1, M32, 0x7FFFFFFF) for idx in (0, 1, 2)]
    return "(module " + "\n".join(decls) + ")", calls


def adv_live_segments():
    # At dispatch all values are live. On each edge a different subset
    # dies before a call, follows a backedge, or feeds parallel phi copies.
    # Both call results and memory expose a lost or prematurely reused home.
    count = 28
    locals_ = " ".join(f"(local $v{i} i64)" for i in range(count))
    init = "\n".join(f"local.get $seed i64.const {2*i+3} i64.mul i64.const {i} i64.add local.set $v{i}"
                     for i in range(count))
    arms = []
    for case in range(4):
        indices = [(case + j*5) % count for j in range(count)]
        body = []
        for j, i in enumerate(indices):
            if j == 7 + 2*case:
                body.append(f"local.get $v{i} local.get $v{indices[-1]} local.get $pick "
                            f"call_indirect (type $mix) local.set $v{i} local.set $v{indices[-1]}")
            body.append(f"local.get $v{i} local.get $v{indices[j-1]} i64.xor "
                        f"i64.const {j+1} i64.rotl local.set $v{i}")
        arms.append("end\n" + "\n".join(body) + "\nbr $join")
    stores = "\n".join(f"i32.const {i*8} local.get $v{i} i64.store" for i in range(count))
    wat = f"""(module (memory 1)
      (type $mix (func (param i64 i64) (result i64 i64)))
      (table 2 funcref) (elem (i32.const 0) $add $sub)
      (func $add (type $mix) local.get 0 local.get 1 i64.add local.get 1)
      (func $sub (type $mix) local.get 1 local.get 0 local.get 1 i64.sub)
      (func (export "dispatch") (param $seed i64) (param $n i32) (param $pick i32) (result i64 i64)
        {locals_}
        {init}
        loop $again
          block $join block $d block $c block $b block $a
            local.get $n i32.const 3 i32.and br_table $a $b $c $d
            {" ".join(arms)}
          end
          local.get $n i32.const 1 i32.sub local.tee $n br_if $again
        end
        {stores}
        local.get $v0 local.get $v27))"""
    return wat, [("dispatch", [seed, n, pick], "ok" if pick < 2 else "trap")
                 for seed in (0, 0x123456789ABCDEF0, M64) for n in (1, 2, 3, 4, 19)
                 for pick in (0, 1, 2)]


def adv_cold_holes():
    # Cold panic blocks read hot loop values. Their homes may be reused
    # between the entering branch and the block. The panic helpers write
    # memory before the trap, so every argument is observable.
    body = []
    for k in range(10):
        body.append(f"local.get $t{k} local.get $v i32.const {2*k+3} i32.mul i32.add local.get $t{(k+3)%10} i32.const {k%5+1} i32.rotl i32.xor local.set $t{k}")
    mix = "\n".join(body)
    fold = " ".join(f"local.get $t{k} i32.xor" for k in range(10))
    locs = " ".join(f"(local $t{k} i32)" for k in range(10))
    wat = f"""(module
      (memory 1)
      (data (i32.const 0) "\01\02\03\04\05\06\07\08\09\0a\0b\0c\0d\0e\0f\10")
      (func $panic (param i32 i32 i32 i32)
        i32.const 4096 local.get 0 i32.store i32.const 4100 local.get 1 i32.store
        i32.const 4104 local.get 2 i32.store i32.const 4108 local.get 3 i32.store)
      (func $note (param i32) i32.const 4112 local.get 0 i32.store)
      (func $fpanic (param f64 f64) i32.const 4120 local.get 0 f64.store i32.const 4128 local.get 1 f64.store)
      (func (export "scan") (param $n i32) (param $lim i32) (result i32)
        (local $i i32) (local $v i32) {locs}
        i32.const 7 local.set $t0
        (block $done (loop $top
          local.get $i local.get $n i32.ge_u br_if $done
          local.get $i local.get $lim i32.ge_u
          if local.get $i local.get $lim local.get $t1 local.get $t7 call $panic unreachable end
          local.get $i i32.const 15 i32.and i32.load8_u local.set $v
          {mix}
          local.get $i local.get $t4 i32.const 100 i32.rem_u i32.ge_u
          if local.get $i call $note local.get $t2 local.get $t9 local.get $i local.get $v call $panic unreachable end
          local.get $i i32.const 1 i32.add local.set $i br $top))
        i32.const 0 {fold})
      (func (export "fscan") (param $n i32) (param $lim i32) (result f64)
        (local $i i32) (local $a f64) (local $b f64) (local $best f64) (local $at i32) (local $s f64)
        f64.const -1e300 local.set $best i32.const -1 local.set $at
        (block $done (loop $top
          local.get $i local.get $n i32.ge_u br_if $done
          local.get $i i32.const 15 i32.and i32.load8_u f64.convert_i32_u local.set $s
          local.get $a local.get $s f64.add local.set $a
          local.get $b local.get $a f64.mul f64.const 0.5 f64.add local.set $b
          local.get $i local.get $lim i32.ge_u
          if local.get $a local.get $b call $fpanic unreachable end
          local.get $s local.get $best f64.gt
          local.set $v
          local.get $s local.get $best local.get $v select local.set $best
          local.get $i local.get $at local.get $v select local.set $at
          local.get $i i32.const 1 i32.add local.set $i br $top))
        local.get $best local.get $at f64.convert_i32_s f64.add local.get $b f64.add))"""
    wat = wat.replace("(local $s f64)", "(local $s f64) (local $v i32)")
    calls = []
    for n, lim in ((0, 0), (1, 5), (16, 64), (64, 64), (65, 64), (200, 13), (300, 1000), (5, 2)):
        calls.append(("scan", [n, lim], None))
        calls.append(("fscan", [n, lim], 1 if n > lim else 0))
    return wat, calls


def adv_cold_calls():
    # A real indirect call clobbers argument and result homes in both banks.
    # The second call still needs inputs from the hot iteration. Observe
    # stores before a trap as well as multi-value returns on a normal exit.
    funcs, calls = [], []
    for exit_kind in ("trap", "return"):
        for length in (0, 80):
            name = f"{exit_kind}_{length}"
            stores = " ".join(f"i32.const {256 + 4*k} local.get $i i32.store" for k in range(length))
            leave = "unreachable" if exit_kind == "trap" else "local.get $a local.get $b"
            funcs.append(f"""(func (export "{name}") (param $n i32) (param $idx i32) (param $bias f64) (result i32 f64)
                (local $i i32) (local $a i32) (local $b f64)
                i32.const 17 local.set $a
                f64.const 7.25 local.set $b
                loop $hot
                  local.get $a i32.const 7 i32.rotl local.get $i i32.xor local.set $a
                  local.get $b f64.const 1.25 f64.mul local.get $i f64.convert_i32_u f64.add local.set $b
                  local.get $i i32.const 1 i32.add local.tee $i local.get $n i32.lt_u br_if $hot
                end
                local.get $i f64.const -17.5 local.get $idx call_indirect (type $sink)
                {stores}
                local.get $a local.get $b local.get $idx call_indirect (type $sink)
                i32.const 32 local.get $a local.get $i i32.add i32.store
                i32.const 40 local.get $b f64.store
                i32.const 48 local.get $bias f64.store
                {leave})""")
            for n in (1, 2, 7, 37):
                calls.extend((name, [n, idx, 0x401199999999999A], "trap" if idx == 2 or exit_kind == "trap" else "ok")
                             for idx in (0, 1, 2))
    return """(module (memory 1)
        (type $sink (func (param i32 f64)))
        (table 2 funcref) (elem (i32.const 0) $left $right)
        (func $left (type $sink)
          i32.const 0 local.get 0 i32.const 5 i32.mul i32.store
          i32.const 8 local.get 1 f64.const 2 f64.mul f64.store)
        (func $right (type $sink)
          i32.const 16 local.get 0 i32.const 9 i32.sub i32.store
          i32.const 24 local.get 1 f64.const 4 f64.sub f64.store)
        """ + " ".join(funcs) + ")", calls


def adv_inline_chains():
    # Hot-loop helper chains the IR inliner may flatten: traps deep inside
    # inlined helpers after memory writes, helpers that keep call_indirect
    # out of line, recursion through an inlinable wrapper near the call
    # depth limit, multi-value helpers and br_table inside a helper.
    wat = """(module
      (type $ii (func (param i32) (result i32)))
      (type $iI (func (param i32) (result i64)))
      (memory 1)
      (table 4 funcref) (elem (i32.const 0) $sq $neg $sq)
      (global $g (mut i32) (i32.const 0))
      (func $sq (type $ii) local.get 0 local.get 0 i32.mul)
      (func $neg (type $ii) i32.const 0 local.get 0 i32.sub)
      (func $leaf (param $x i32) (param $d i32) (result i32)
        (i32.store (i32.const 512) (local.get $x))
        (global.set $g (i32.add (global.get $g) (i32.const 1)))
        (i32.div_s (local.get $x) (local.get $d)))
      (func $mid (param $x i32) (param $d i32) (result i32)
        (i32.add (call $leaf (i32.add (local.get $x) (i32.const 3)) (local.get $d)) (i32.const 1)))
      (func $top (param $x i32) (param $d i32) (result i32)
        (i32.xor (call $mid (local.get $x) (local.get $d)) (i32.load8_u (i32.and (local.get $x) (i32.const 255)))))
      (func (export "chain") (param $n i32) (param $bad i32) (result i32) (local $i i32) (local $s i32)
        (block $d (loop $l
          (br_if $d (i32.ge_u (local.get $i) (local.get $n)))
          (local.set $s (i32.add (local.get $s)
            (call $top (local.get $i) (select (i32.const 0) (i32.const 7) (i32.eq (local.get $i) (local.get $bad))))))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l)))
        (i32.add (local.get $s) (global.get $g)))
      (func $disp (param $k i32) (param $x i32) (result i32)
        (i32.store (i32.const 600) (local.get $k))
        (call_indirect (type $ii) (local.get $x) (local.get $k)))
      (func (export "indirect") (param $n i32) (param $k0 i32) (result i32) (local $i i32) (local $s i32)
        (block $d (loop $l
          (br_if $d (i32.ge_u (local.get $i) (local.get $n)))
          (local.set $s (i32.add (local.get $s) (call $disp (i32.add (local.get $k0) (i32.and (local.get $i) (i32.const 1))) (local.get $i))))
          (local.set $s (i32.add (local.get $s) (call $disp (local.get $k0) (local.get $s))))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l)))
        (local.get $s))
      (func $wrap (param $n i32) (result i32) (call $rec (local.get $n)))
      (func $rec (export "rec") (param $n i32) (result i32)
        (if (result i32) (i32.eqz (local.get $n)) (then (i32.const 0))
          (else (i32.add (i32.const 1) (call $wrap (i32.sub (local.get $n) (i32.const 1)))))))
      (func $pair (param $x i32) (result i32 i64)
        (i32.add (local.get $x) (i32.const 1))
        (i64.mul (i64.extend_i32_u (local.get $x)) (i64.const 3)))
      (func (export "multi") (param $n i32) (result i64) (local $i i32) (local $a i32) (local $b i64)
        (block $d (loop $l
          (br_if $d (i32.ge_u (local.get $i) (local.get $n)))
          (call $pair (local.get $i))
          (local.set $b (i64.add (local.get $b)))
          (local.set $a (i32.add (local.get $a)))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l)))
        (i64.add (local.get $b) (i64.extend_i32_u (local.get $a))))
      (func $cls (param $c i32) (result i32)
        (block $z (block $y (block $x
          (br_table $x $y $z (i32.and (local.get $c) (i32.const 3))))
          (return (i32.const 10)))
          (return (i32.const 20)))
        (i32.load8_u (i32.add (local.get $c) (i32.const 65530))))
      (func (export "table") (param $n i32) (result i32) (local $i i32) (local $s i32)
        (block $d (loop $l
          (br_if $d (i32.ge_u (local.get $i) (local.get $n)))
          (local.set $s (i32.add (local.get $s) (call $cls (local.get $i))))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l)))
        (local.get $s)))"""
    calls = []
    for n, bad in ((0, 99), (20, 99), (20, 5), (300, 299), (64, 0)):
        calls.append(("chain", [n, bad], None))
    for n, k in ((10, 0), (10, 1), (5, 2), (5, 3), (5, 4), (40, 1)):
        calls.append(("indirect", [n, k], None))
    for n in (0, 10, 500, 511, 512, 513, 1000, 5000, 8190, 8191, 8192, 20000):
        calls.append(("rec", [n], None))
    for n in (0, 1, 100):
        calls.append(("multi", [n], None))
    for n in (0, 3, 4, 8, 9):
        calls.append(("table", [n], None))
    return wat, calls


def adv_bounds_fold():
    # Signed bounds checks the nonnegative fold must keep, next to the
    # shapes it removes, and base + k forwarding where the i32 add wraps.
    wat = """(module
      (memory 1)
      (data (i32.const 0) "\01\02\03\04\05\06\07\08\09\0a\0b\0c\0d\0e\0f\10")
      (func (export "neg_iv") (param $i i32) (param $n i32) (result i32) (local $s i32)
        (block $d (loop $l
          (br_if $d (i32.ge_s (local.get $i) (local.get $n)))
          (if (i32.lt_s (local.get $i) (i32.const 0)) (then unreachable))
          (local.set $s (i32.add (local.get $s) (i32.load8_u (i32.and (local.get $i) (i32.const 15)))))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l)))
        (local.get $s))
      (func (export "wrap_iv") (param $i i32) (param $n i32) (result i32) (local $s i32)
        ;; Unsigned guard: i + 1 can reach 2^31 and the signed test must trap.
        (block $d (loop $l
          (br_if $d (i32.ge_u (local.get $i) (local.get $n)))
          (if (i32.lt_s (local.get $i) (i32.const 0)) (then unreachable))
          (local.set $s (i32.add (local.get $s) (local.get $i)))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l)))
        (local.get $s))
      (func (export "pair_iv") (param $n i32) (param $m i32) (result i32) (local $i i32) (local $j i32) (local $s i32)
        ;; Double step through if-result joins; the inner guard is unsigned
        ;; against m, so j may be negative when m is huge.
        (local.set $i (local.get $m))
        (local.set $i (i32.const 0))
        (block $d (loop $l
          (br_if $d (i32.ge_s (local.get $i) (local.get $n)))
          (if (i32.lt_s (local.get $i) (i32.const 0)) (then unreachable))
          (if (if (result i32) (i32.eq (i32.load8_u (i32.and (local.get $i) (i32.const 15))) (i32.const 3))
                (then (if (result i32) (i32.lt_s (local.tee $j (i32.add (local.get $i) (i32.const 1))) (local.get $n))
                  (then (if (i32.lt_s (local.get $j) (i32.const 0)) (then unreachable)) (i32.const 1))
                  (else (i32.const 0))))
                (else (i32.const 0)))
            (then (local.set $i (i32.add (local.get $i) (i32.const 1)))))
          (if (i32.lt_u (local.get $i) (local.get $m)) (then
            (local.set $j (i32.add (local.get $i) (i32.const 1)))
            (if (i32.lt_s (local.get $j) (i32.const 0)) (then unreachable))))
          (local.set $s (i32.add (local.get $s) (local.get $i)))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l)))
        (local.get $s))
      (func (export "back1") (param $n i32) (param $guard i32) (result i32) (local $i i32) (local $s i32)
        ;; i - 1 is negative at i = 0 unless the guard skips it.
        (block $d (loop $l
          (br_if $d (i32.ge_s (local.get $i) (local.get $n)))
          (if (i32.or (local.get $i) (i32.eqz (local.get $guard))) (then
            (if (i32.gt_s (i32.sub (local.get $i) (i32.const 1)) (i32.sub (local.get $n) (i32.const 1))) (then unreachable))
            (if (i32.lt_s (i32.sub (local.get $i) (i32.const 1)) (i32.const 0)) (then unreachable))
            (local.set $s (i32.add (local.get $s) (local.get $i)))))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l)))
        (local.get $s))
      (func (export "le_rel") (param $n i32) (result i32) (local $i i32) (local $s i32)
        ;; A non-strict guard admits i = n, where (i-1) >=s (n-1) holds.
        (block $d (loop $l
          (br_if $d (i32.gt_s (local.get $i) (local.get $n)))
          (if (i32.ge_s (i32.sub (local.get $i) (i32.const 1)) (i32.sub (local.get $n) (i32.const 1))) (then
            (local.set $s (i32.add (local.get $s) (i32.const 1000)))))
          (local.set $s (i32.add (local.get $s) (local.get $i)))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l)))
        (local.get $s))
      (func (export "fwd_wrap") (param $p i32) (param $v i32) (result i32)
        ;; p + 16 wraps for p near 2^32: the store lands low, the load at
        ;; p offset 16 must trap rather than see the stored value.
        (i32.store (i32.add (local.get $p) (i32.const 16)) (local.get $v))
        (i32.load offset=16 (local.get $p)))
      (func (export "fwd_norm") (param $p i32) (param $v i64) (result i64)
        (i32.store offset=88 (local.get $p) (i32.const 0))
        (i64.store offset=8 (i32.add (local.get $p) (i32.const 32)) (local.get $v))
        (i32.store8 offset=41 (local.get $p) (i32.const 171))
        (i64.add (i64.load offset=40 (local.get $p))
                 (i64.load offset=8 (i32.add (local.get $p) (i32.const 32)))))
      (func (export "fwd_arm") (param $p i32) (param $c i32) (result i32) (local $x i32)
        (local.set $x (i32.load (local.get $p)))
        (if (local.get $c) (then
          (i32.store (local.get $p) (i32.add (local.get $x) (i32.const 5)))
          (return (i32.load (local.get $p)))))
        (i32.add (local.get $x) (i32.load (local.get $p)))))"""
    calls = []
    for a, n in ((-3, 5), (0, 5), (0, 0), (2147483646, 2147483647), (-2147483648, -2147483647)):
        calls.append(("neg_iv", [a & 0xFFFFFFFF, n & 0xFFFFFFFF], None))
    for a, n in ((0, 9), (0x7FFFFFFD, 0x80000004), (0x7FFFFFFF, 0x80000001), (5, 3)):
        calls.append(("wrap_iv", [a, n], None))
    for n, m in ((40, 0), (40, 40), (40, 0xFFFFFFFF), (0, 7), (17, 3)):
        calls.append(("pair_iv", [n, m], None))
    for n, g in ((5, 1), (5, 0), (1, 0), (0, 0), (9, 1)):
        calls.append(("back1", [n, g], None))
    for n in (0, 3, 10, 0x7FFFFFFE):
        if n < 100:
            calls.append(("le_rel", [n], None))
    for p in (100, 0xFFFFFFF8, 0xFFFFFFF0, 65520, 65536 - 20):
        calls.append(("fwd_wrap", [p, 0x1234], None))
    for p in (200, 65536 - 96, 65536 - 40, 0xFFFFFFE8):
        calls.append(("fwd_norm", [p, 0x0102030405060708], None))
    for c in (0, 1):
        calls.append(("fwd_arm", [64, c], None))
    return wat, calls


def adv_byte_swap():
    # Byte reversals written as shift/mask/rotate trees become rev/bswap.
    # Near misses (overlapping bytes, partial masks, odd shifts, two roots,
    # a missing byte) must stay ordinary arithmetic.
    wat = """(module
      (func (export "s32") (param $x i32) (result i32)
        (i32.or (i32.or (i32.shl (local.get $x) (i32.const 24)) (i32.shl (i32.and (local.get $x) (i32.const 0xff00)) (i32.const 8)))
                (i32.or (i32.and (i32.shr_u (local.get $x) (i32.const 8)) (i32.const 0xff00)) (i32.shr_u (local.get $x) (i32.const 24)))))
      (func (export "r32") (param $x i32) (result i32)
        (i32.or (i32.and (i32.rotr (local.get $x) (i32.const 8)) (i32.const 0xff00ff00))
                (i32.and (i32.rotl (local.get $x) (i32.const 8)) (i32.const 0x00ff00ff))))
      (func (export "o32") (param $x i32) (result i32)
        ;; overlapping: byte 1 twice
        (i32.or (i32.or (i32.shl (local.get $x) (i32.const 24)) (i32.shl (i32.and (local.get $x) (i32.const 0xffff)) (i32.const 8)))
                (i32.or (i32.and (i32.shr_u (local.get $x) (i32.const 8)) (i32.const 0xff00)) (i32.shr_u (local.get $x) (i32.const 24)))))
      (func (export "p32") (param $x i32) (result i32)
        ;; partial mask 0xf00
        (i32.or (i32.or (i32.shl (local.get $x) (i32.const 24)) (i32.shl (i32.and (local.get $x) (i32.const 0xf00)) (i32.const 8)))
                (i32.or (i32.and (i32.shr_u (local.get $x) (i32.const 8)) (i32.const 0xff00)) (i32.shr_u (local.get $x) (i32.const 24)))))
      (func (export "h32") (param $x i32) (result i32)
        ;; shift by 25: not byte granular
        (i32.or (i32.or (i32.shl (local.get $x) (i32.const 25)) (i32.shl (i32.and (local.get $x) (i32.const 0xff00)) (i32.const 8)))
                (i32.or (i32.and (i32.shr_u (local.get $x) (i32.const 8)) (i32.const 0xff00)) (i32.shr_u (local.get $x) (i32.const 24)))))
      (func (export "t32") (param $x i32) (param $y i32) (result i32)
        ;; two roots
        (i32.or (i32.or (i32.shl (local.get $x) (i32.const 24)) (i32.shl (i32.and (local.get $y) (i32.const 0xff00)) (i32.const 8)))
                (i32.or (i32.and (i32.shr_u (local.get $x) (i32.const 8)) (i32.const 0xff00)) (i32.shr_u (local.get $x) (i32.const 24)))))
      (func (export "m32") (param $x i32) (result i32)
        ;; byte 2 missing
        (i32.or (i32.shl (local.get $x) (i32.const 24))
                (i32.or (i32.and (i32.shr_u (local.get $x) (i32.const 8)) (i32.const 0xff00)) (i32.shr_u (local.get $x) (i32.const 24)))))
      (func (export "s64") (param $x i64) (result i64) (local $t i64)
        (local.set $t (i64.or (i64.and (i64.shr_u (local.get $x) (i64.const 8)) (i64.const 0x00ff00ff00ff00ff))
                              (i64.and (i64.shl (local.get $x) (i64.const 8)) (i64.const 0xff00ff00ff00ff00))))
        (local.set $t (i64.or (i64.and (i64.shr_u (local.get $t) (i64.const 16)) (i64.const 0x0000ffff0000ffff))
                              (i64.and (i64.shl (local.get $t) (i64.const 16)) (i64.const 0xffff0000ffff0000))))
        (i64.rotl (local.get $t) (i64.const 32)))
      (func (export "w64") (param $x i64) (result i64)
        (i64.or (i64.or (i64.or (i64.shl (local.get $x) (i64.const 56)) (i64.shl (i64.and (local.get $x) (i64.const 0xff00)) (i64.const 40)))
                        (i64.or (i64.shl (i64.and (local.get $x) (i64.const 0xff0000)) (i64.const 24)) (i64.shl (i64.and (local.get $x) (i64.const 0xff000000)) (i64.const 8))))
                (i64.or (i64.or (i64.and (i64.shr_u (local.get $x) (i64.const 8)) (i64.const 0xff000000)) (i64.and (i64.shr_u (local.get $x) (i64.const 24)) (i64.const 0xff0000)))
                        (i64.or (i64.and (i64.shr_u (local.get $x) (i64.const 40)) (i64.const 0xff00)) (i64.shr_u (local.get $x) (i64.const 56))))))
      (func (export "loop32") (param $n i32) (result i32) (local $i i32) (local $s i32) (local $v i32)
        (block $d (loop $l
          (br_if $d (i32.ge_u (local.get $i) (local.get $n)))
          (local.set $v (i32.add (local.get $i) (i32.const 0x12345678)))
          (local.set $s (i32.xor (i32.rotl (local.get $s) (i32.const 5))
            (i32.or (i32.or (i32.shl (local.get $v) (i32.const 24)) (i32.shl (i32.and (local.get $v) (i32.const 0xff00)) (i32.const 8)))
                    (i32.or (i32.and (i32.shr_u (local.get $v) (i32.const 8)) (i32.const 0xff00)) (i32.shr_u (local.get $v) (i32.const 24))))))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l)))
        (local.get $s)))"""
    calls = []
    xs = (0, 1, 0x12345678, 0x80000001, 0xFFFFFFFF, 0xDEADBEEF, 0x00FF00FF)
    for name in ("s32", "r32", "o32", "p32", "h32", "m32"):
        for x in xs:
            calls.append((name, [x], None))
    for x in xs:
        calls.append(("t32", [x, 0xCAFEBABE], None))
    for x in (0, 1, 0x0123456789ABCDEF, 0xFFFFFFFFFFFFFFFF, 0x8000000000000001):
        calls.append(("s64", [x], None))
        calls.append(("w64", [x], None))
    for n in (0, 1, 17, 300):
        calls.append(("loop32", [n], None))
    return wat, calls


def adv_mul_halves():
    # 64x64-bit products assembled from 32-bit halves become mul + mulhu
    # (UMULH / MULX). compiler-rt __multi3 and LLVM's inline expansion, both
    # operand orders, extend_u(wrap) halves, extra addends, a pressure loop
    # keeping many values live across the multiply, and near misses that
    # must stay ordinary arithmetic.
    def hi(x, y, c1, c2, tail, shift_ll="32"):
        return f"""(local.set $ll (i64.mul (i64.and (local.get {x}) (i64.const 0xffffffff)) (i64.and (local.get {y}) (i64.const 0xffffffff))))
        (local.set $t (i64.add (i64.shr_u (local.get $ll) (i64.const {shift_ll})) {c1}))
        (local.set $u (i64.add (i64.and (local.get $t) (i64.const 0xffffffff)) {c2}))
        {tail}"""
    lo = lambda v: f"(i64.and (local.get {v}) (i64.const 0xffffffff))"
    lox = lambda v: f"(i64.extend_i32_u (i32.wrap_i64 (local.get {v})))"
    hi32 = lambda v: f"(i64.shr_u (local.get {v}) (i64.const 32))"
    hh = f"(i64.mul {hi32('$x')} {hi32('$y')})"
    hsum = f"(i64.add (i64.add {hh} (i64.shr_u (local.get $t) (i64.const 32))) (i64.shr_u (local.get $u) (i64.const 32)))"
    locals_ = "(local $ll i64) (local $t i64) (local $u i64)"
    wat = f"""(module (memory (export "mem") 1)
      (func (export "multi3") (param i32 i64 i64 i64 i64) (local i64)
        local.get 0 local.get 4 local.get 1 i64.mul local.get 2 local.get 3 i64.mul i64.add
        local.get 3 i64.const 32 i64.shr_u local.tee 2 local.get 1 i64.const 32 i64.shr_u local.tee 4 i64.mul i64.add
        local.get 3 i64.const 4294967295 i64.and local.tee 3 local.get 1 i64.const 4294967295 i64.and local.tee 1 i64.mul
        local.tee 5 i64.const 32 i64.shr_u local.get 3 local.get 4 i64.mul i64.add local.tee 3 i64.const 32 i64.shr_u i64.add
        local.get 3 i64.const 4294967295 i64.and local.get 2 local.get 1 i64.mul i64.add local.tee 1 i64.const 32 i64.shr_u i64.add
        i64.store offset=8
        local.get 0 local.get 1 i64.const 32 i64.shl local.get 5 i64.const 4294967295 i64.and i64.or i64.store)
      (func (export "hi") (param $x i64) (param $y i64) (result i64) {locals_}
        {hi('$x', '$y', f"(i64.mul {lo('$x')} {hi32('$y')})", f"(i64.mul {hi32('$x')} {lo('$y')})", hsum)})
      (func (export "hi_swap") (param $x i64) (param $y i64) (result i64) {locals_}
        {hi('$x', '$y', f"(i64.mul {hi32('$x')} {lox('$y')})", f"(i64.mul {hi32('$y')} {lox('$x')})",
            f"(i64.add (i64.shr_u (local.get $u) (i64.const 32)) (i64.add (i64.shr_u (local.get $t) (i64.const 32)) (i64.mul {hi32('$y')} {hi32('$x')})))")})
      (func (export "lo") (param $x i64) (param $y i64) (result i64) {locals_}
        {hi('$x', '$y', f"(i64.mul {lo('$x')} {hi32('$y')})", f"(i64.mul {hi32('$x')} {lo('$y')})",
            "(i64.or (i64.shl (local.get $u) (i64.const 32)) (i64.and (local.get $ll) (i64.const 0xffffffff)))")})
      (func (export "lo_add") (param $x i64) (param $y i64) (result i64) {locals_}
        {hi('$x', '$y', f"(i64.mul {lo('$x')} {hi32('$y')})", f"(i64.mul {hi32('$x')} {lo('$y')})",
            "(i64.add (i64.and (local.get $ll) (i64.const 0xffffffff)) (i64.shl (local.get $u) (i64.const 32)))")})
      (func (export "extra") (param $x i64) (param $y i64) (param $a i64) (param $b i64) (result i64) {locals_}
        {hi('$x', '$y', f"(i64.mul {lo('$x')} {hi32('$y')})", f"(i64.mul {hi32('$x')} {lo('$y')})",
            f"(i64.add (i64.add (i64.add (local.get $a) {hsum}) (local.get $b)) (local.get $u))")})
      (func (export "miss_shift") (param $x i64) (param $y i64) (result i64) {locals_}
        {hi('$x', '$y', f"(i64.mul {lo('$x')} {hi32('$y')})", f"(i64.mul {hi32('$x')} {lo('$y')})", hsum, shift_ll="31")})
      (func (export "miss_cross") (param $x i64) (param $y i64) (result i64) {locals_}
        {hi('$x', '$y', f"(i64.mul {lo('$x')} {hi32('$y')})", f"(i64.mul {hi32('$x')} {lo('$x')})", hsum)})
      (func (export "miss_hh") (param $x i64) (param $y i64) (result i64) {locals_}
        {hi('$x', '$y', f"(i64.mul {lo('$x')} {hi32('$y')})", f"(i64.mul {hi32('$x')} {lo('$y')})",
            f"(i64.add (i64.add (i64.mul {hi32('$x')} {hi32('$x')}) (i64.shr_u (local.get $t) (i64.const 32))) (i64.shr_u (local.get $u) (i64.const 32)))")})
      (func (export "loop") (param $n i32) (param $p i64) (param $q i64) (param $r i64) (param $s i64) (result i64)
        (local $i i32) (local $x i64) (local $y i64) {locals_} (local $acc i64)
        (local.set $x (local.get $q)) (local.set $y (local.get $r))
        (block $d (loop $l
          (br_if $d (i32.ge_u (local.get $i) (local.get $n)))
          {hi('$x', '$y', f"(i64.mul {lo('$x')} {hi32('$y')})", f"(i64.mul {hi32('$x')} {lo('$y')})",
              f"(local.set $acc (i64.xor (i64.rotl (local.get $acc) (i64.const 7)) (i64.add {hsum} (i64.add (local.get $p) (local.get $s)))))")}
          (local.set $x (i64.add (i64.mul (local.get $x) (i64.const 0x9E3779B97F4A7C15)) (local.get $acc)))
          (local.set $y (i64.xor (local.get $y) (i64.shl (local.get $x) (i64.const 13))))
          (local.set $p (i64.add (local.get $p) (local.get $y)))
          (local.set $s (i64.sub (local.get $s) (local.get $x)))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l)))
        (i64.add (i64.add (local.get $acc) (local.get $p)) (i64.add (local.get $s) (local.get $y)))))"""
    vals = (0, 1, 0xFFFFFFFF, 0x100000000, 0xFFFFFFFFFFFFFFFF, 0x8000000000000000,
            0x0123456789ABCDEF, 0xFFFFFFFF00000001, 0xDEADBEEFCAFEBABE)
    calls = []
    for a in vals:
        for b in vals:
            for name in ("hi", "hi_swap", "lo", "lo_add", "miss_shift", "miss_cross", "miss_hh"):
                calls.append((name, [a, b], None))
            calls.append(("extra", [a, b, 0x1111111111111111, 0xF0F0F0F0F0F0F0F0], None))
            calls.append(("multi3", [16, a, b ^ 0x5555, b, a ^ 0xAAAA], None))
    for n in (0, 1, 7, 100):
        calls.append(("loop", [n, 3, 0x0123456789ABCDEF, 0xFEDCBA9876543210, 0xFFFFFFFF], None))
    return wat, calls


def adv_block_merge():
    # Constant-folded branches leave jump chains: the merged block must keep
    # phi predecessors, loop latches, br_table targets and traps right.
    wat = """(module (memory 1)
      (func (export "chain") (param $x i32) (param $n i32) (result i32) (local $i i32) (local $s i32)
        (block $d (loop $l
          (br_if $d (i32.ge_u (local.get $i) (local.get $n)))
          (if (i32.const 1) (then (local.set $s (i32.xor (local.get $s) (i32.shr_u (local.get $x) (i32.const 3))))))
          (local.set $s (i32.add (local.get $s) (i32.rotr (local.get $x) (i32.const 7))))
          (if (i32.eqz (i32.const 0)) (then (local.set $x (i32.add (local.get $x) (local.get $i)))))
          (local.set $s (if (result i32) (i32.and (local.get $i) (i32.const 1))
                          (then (i32.add (local.get $s) (i32.const 3))) (else (i32.sub (local.get $s) (local.get $x)))))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l)))
        (local.get $s))
      (func (export "tab") (param $x i32) (param $n i32) (result i32) (local $i i32) (local $s i32)
        (block $d (loop $l
          (br_if $d (i32.ge_u (local.get $i) (local.get $n)))
          (if (i32.const 1) (then (nop)))
          (block $c (block $b (block $a
            (br_table $a $b $c (i32.and (i32.add (local.get $x) (local.get $i)) (i32.const 3))))
            (local.set $s (i32.add (local.get $s) (i32.const 11))) (br $c))
            (local.set $s (i32.mul (local.get $s) (i32.const 3))))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l)))
        (local.get $s))
      (func (export "trap") (param $p i32) (param $n i32) (result i32) (local $i i32) (local $s i32)
        (block $d (loop $l
          (br_if $d (i32.ge_u (local.get $i) (local.get $n)))
          (if (i32.const 1) (then (local.set $s (i32.add (local.get $s) (i32.load (local.get $p))))))
          (if (i32.const 1) (then (local.set $s (i32.div_u (local.get $s) (i32.sub (local.get $n) (local.get $i))))))
          (local.set $p (i32.add (local.get $p) (i32.const 4096)))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l)))
        (local.get $s)))"""
    calls = []
    for x, n in ((0, 0), (1, 1), (0x12345678, 7), (0xFFFFFFFF, 33), (5, 100)):
        calls.append(("chain", [x, n], None))
        calls.append(("tab", [x, n], None))
    for p, n in ((0, 3), (65536 - 4, 1), (65536 - 4, 2), (60000, 5), (0xFFFFFFF0, 1)):
        calls.append(("trap", [p, n], None))
    return wat, calls


def adv_call_save_recolor():
    # A call result coalesced into its join phi's register must not share it
    # with a caller-saved value whose interval spans the call only because a
    # later arm reads it: that value's reload after the call would clobber it.
    funcs = ['(type $t (func (param i32) (result i32)))', '(table 2 funcref)', '(elem (i32.const 0) $g $g)',
             '(func $g (param $x i32) (result i32) (i32.add (i32.mul (local.get $x) (i32.const 5)) (i32.const 1)))']
    calls = []
    for press in (8, 10, 12, 14):
        for nu, fill in ((4, 0), (4, 6), (6, 0), (6, 6)):
            name = f"cs{press}_{nu}_{fill}"
            locs = " ".join(f"(local $p{k} i32)" for k in range(press))
            body = "".join(f"(local.set $p{k} (i32.add (local.get $a) (i32.const {k * 17 + 3})))" for k in range(press))
            body += "(local.set $u (i32.xor (i32.load (i32.and (local.get $a) (i32.const 60))) (local.get $a)))"
            other = "(local.get $u)"
            for k in range(1, nu):
                other = f"(i32.add (i32.rotl {other} (i32.const {k})) (local.get $u))"
                if k == 1:
                    for f in range(fill):
                        other = f"(i32.xor (i32.mul {other} (local.get $p{f % press})) (local.get $p{(f + 3) % press}))"
            body += f"""(local.set $x (if (result i32) (i32.and (local.get $c) (i32.const 1))
                (then (call_indirect (type $t) (local.get $a) (i32.shr_u (local.get $c) (i32.const 31))))
                (else {other})))"""
            res = "(local.get $x)"
            for rep in range(3):
                for k in range(press):
                    res = f"(i32.xor (i32.rotl {res} (i32.const {rep + 1})) (local.get $p{k}))"
            funcs.append(f"""(func (export "{name}") (param $a i32) (param $c i32) (result i32) (local $u i32) (local $x i32) {locs}
              {body} {res})""")
            for a, c in ((0, 1), (1, 0), (0x1234567, 1), (0x7FFFFFFF, 2), (77, 3)):
                calls.append((name, [a, c], None))
    return ('(module (memory 1) (data (i32.const 0) "\\13\\57\\9b\\df\\02\\46\\8a\\ce\\11\\22\\33\\44") ' +
            " ".join(funcs) + ")", calls)

def adv_bool_thread():
    # Short-circuit && / || and boolean flags: joins that only branch on a
    # phi of truth values are threaded. Non-0/1 truth values, i64-free
    # conditions, values also used after the join and loop latches must
    # keep exact semantics.
    wat = """(module (memory 1)
      (func (export "andor") (param $a i32) (param $b i32) (param $n i32) (result i32) (local $i i32) (local $s i32)
        (block $d (loop $l
          (br_if $d (i32.ge_u (local.get $i) (local.get $n)))
          (if (if (result i32) (i32.eq (i32.and (local.get $a) (i32.const 7)) (i32.const 3))
                (then (i32.ne (local.get $b) (local.get $i))) (else (i32.const 0)))
            (then (local.set $s (i32.add (local.get $s) (i32.const 5))))
            (else (local.set $s (i32.xor (local.get $s) (local.get $i)))))
          (if (if (result i32) (i32.lt_u (local.get $i) (i32.const 4))
                (then (i32.const 1)) (else (i32.gt_s (local.get $a) (local.get $i))))
            (then (local.set $a (i32.add (local.get $a) (i32.const 1)))))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l)))
        (i32.add (local.get $s) (local.get $a)))
      (func (export "truthy") (param $a i32) (param $b i32) (result i32) (local $t i32)
        ;; non-boolean truth values flow through the phi
        (local.set $t (if (result i32) (local.get $a) (then (i32.and (local.get $b) (i32.const 0xF0))) (else (i32.const 2))))
        (if (result i32) (local.get $t) (then (i32.const 11)) (else (i32.const 22))))
      (func (export "used") (param $a i32) (param $b i32) (result i32) (local $t i32)
        ;; the phi is also used after the branch, so it must stay
        (local.set $t (if (result i32) (local.get $a) (then (i32.eq (local.get $b) (i32.const 9))) (else (i32.const 1))))
        (if (result i32) (local.get $t) (then (i32.add (local.get $t) (i32.const 40))) (else (i32.const 7))))
      (func (export "latch") (param $n i32) (result i32) (local $i i32) (local $s i32)
        (loop $l
          (local.set $s (i32.add (local.get $s) (local.get $i)))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br_if $l (if (result i32) (i32.lt_u (local.get $i) (local.get $n))
                      (then (i32.ne (i32.and (local.get $s) (i32.const 1023)) (i32.const 1000))) (else (i32.const 0)))))
        (local.get $s))
      (func (export "trapjoin") (param $p i32) (param $a i32) (result i32)
        (if (result i32) (if (result i32) (local.get $a) (then (i32.load8_u (local.get $p))) (else (i32.const 0)))
          (then (i32.load (local.get $p))) (else (i32.const 3)))))"""
    calls = []
    for a, b, n in ((0, 0, 0), (3, 1, 10), (11, 5, 33), (0xFFFFFFFF, 7, 64), (19, 19, 100)):
        calls.append(("andor", [a, b, n], None))
    for a, b in ((0, 0), (1, 0), (1, 0x10), (0x80000000, 0xFF), (5, 9), (0, 9)):
        calls.append(("truthy", [a, b], None))
        calls.append(("used", [a, b], None))
    for n in (0, 1, 2, 45, 46, 500):
        calls.append(("latch", [n], None))
    for p, a in ((0, 0), (0, 1), (65535, 1), (65535, 0), (65536, 1), (65533, 1), (8, 1)):
        calls.append(("trapjoin", [p, a], None))
    return wat, calls


def adv_bool_fold():
    # x & 1, x != 0 and x == 1 fold to x only when x is provably 0/1
    # (compares, eqz, 0/1 phis, and/or/xor of them, shr_u 31). Near misses
    # (a 2 in a phi, shr_u 30, a loaded byte) must keep the operation.
    wat = """(module (memory 1)
      (data (i32.const 0) "\\01\\02\\00\\ff")
      (func (export "state") (param $p i32) (param $n i32) (result i32) (local $i i32) (local $f i32) (local $s i32)
        (block $d (loop $l
          (br_if $d (i32.ge_u (local.get $i) (local.get $n)))
          (if (i32.and (local.get $f) (i32.const 1))
            (then (local.set $f (i32.ne (i32.load8_u (i32.and (local.get $i) (i32.const 3))) (i32.const 2))))
            (else (local.set $f (i32.eqz (i32.and (local.get $i) (i32.const 1))))
                  (local.set $s (i32.add (local.get $s) (i32.const 1)))))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l)))
        (i32.add (i32.mul (local.get $s) (i32.const 10)) (local.get $f)))
      (func (export "near") (param $a i32) (param $b i32) (result i32) (local $t i32)
        (local.set $t (if (result i32) (local.get $a) (then (i32.const 2)) (else (i32.lt_s (local.get $b) (i32.const 0)))))
        (i32.add (i32.and (local.get $t) (i32.const 1))
          (i32.add (i32.ne (i32.shr_u (local.get $b) (i32.const 30)) (i32.const 0))
            (i32.add (i32.eq (i32.shr_u (local.get $b) (i32.const 31)) (i32.const 1))
                     (i32.ne (i32.load8_u (i32.and (local.get $a) (i32.const 3))) (i32.const 0))))))
      (func (export "mix") (param $a i32) (param $b i32) (result i32)
        (i32.add (i32.and (i32.xor (i32.eqz (local.get $a)) (i32.gt_u (local.get $b) (i32.const 5))) (i32.const 1))
                 (i32.mul (i32.const 4) (i32.ne (i32.or (i32.lt_s (local.get $a) (local.get $b)) (i32.eqz (local.get $b))) (i32.const 0))))))"""
    calls = []
    for n in (0, 1, 2, 3, 17, 100):
        calls.append(("state", [0, n], None))
    for a, b in ((0, 0), (1, 0), (0, 0xFFFFFFFF), (3, 0x40000000), (2, 0x80000000), (0, 6), (7, 3)):
        calls.append(("near", [a, b], None))
        calls.append(("mix", [a, b], None))
    return wat, calls


def adv_canon_cfg():
    # Pre-optimization canonicalization (src/ir_canon.clvr): every shape the
    # canonicalizer rewrites, at the boundaries where a wrong rewrite would
    # show. Constants on the left of commutative operators and ordered
    # compares, subtraction of negative constants, reassociated constant
    # chains (with wrap-around), identities and absorbing constants, shift
    # counts at and beyond the width, equal operands, wrap/extend and
    # sign-extension pairs, eqz chains on non-boolean values, branches on
    # eqz / ne 0 / eq 0 (and on i64 compares with only high bits set, which
    # must keep their 64-bit test), constant branch conditions, empty
    # if-arms and else-only ifs, latches reached by conditional branches,
    # a loop whose body starts with an inlined call (no edge may enter the
    # inlined frame), and a callee padded with moves and constant arithmetic
    # called from a loop.
    funcs = []
    calls = []
    i32v = [0, 1, 2, 5, 0x7F, 0x80, 0x7FFF, 0x8000, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFE, 0xFFFFFFFF]
    i64v = [0, 1, 5, 0xFFFFFFFF, 0x100000000, 0x8000000000000000, (1 << 63) - 1, M64, 0x123456789ABCDEF0]
    for ty, vals, m in (("i32", i32v, "0xFFFFFFFF"), ("i64", i64v, "0xFFFFFFFFFFFFFFFF")):
        w = 32 if ty == "i32" else 64
        exprs = [
            f"({ty}.add ({ty}.const 16) (local.get $x))",
            f"({ty}.sub (local.get $x) ({ty}.const -8))",
            f"({ty}.sub (local.get $x) ({ty}.const -1))",
            f"({ty}.sub ({ty}.const 3) (local.get $x))",
            f"({ty}.add ({ty}.add (local.get $x) ({ty}.const 0x7FFFFFFF)) ({ty}.const 0x7FFFFFFF))",
            f"({ty}.xor ({ty}.xor (local.get $x) ({ty}.const 0x5A5A)) ({ty}.const 0x5A5A))",
            f"({ty}.mul ({ty}.mul ({ty}.const 3) (local.get $x)) ({ty}.const 7))",
            f"({ty}.and ({ty}.and (local.get $x) ({ty}.const 0xFF0)) ({ty}.const 0x3C))",
            f"({ty}.or ({ty}.or ({ty}.const 1) (local.get $x)) ({ty}.const 0x80))",
            f"({ty}.mul (local.get $x) ({ty}.const 1))",
            f"({ty}.and (local.get $x) ({ty}.const -1))",
            f"({ty}.or (local.get $x) ({ty}.const -1))",
            f"({ty}.mul (local.get $x) ({ty}.const 0))",
            f"({ty}.shl (local.get $x) ({ty}.const {w}))",
            f"({ty}.shr_s (local.get $x) ({ty}.const {w + 1}))",
            f"({ty}.shr_u (local.get $x) ({ty}.const {2 * w - 1}))",
            f"({ty}.rotl (local.get $x) ({ty}.const {w}))",
            f"({ty}.rotr (local.get $x) ({ty}.const {w + 3}))",
            f"({ty}.sub (local.get $x) (local.get $x))",
            f"({ty}.xor (local.get $y) (local.get $y))",
            f"({ty}.add (local.get $x) (local.get $x))",
            f"({ty}.and (local.get $y) (local.get $y))",
            f"({ty}.sub ({ty}.sub (local.get $x) ({ty}.const 5)) ({ty}.const -5))",
            f"({ty}.add (local.get $y) (local.get $x))",
            f"({ty}.xor ({ty}.const 1202534094) ({ty}.sub ({ty}.add (local.get $x) ({ty}.const 1202534094)) ({ty}.const 1202534094)))",
        ]
        cmps = []
        for op in ("eq", "ne", "lt_s", "lt_u", "gt_s", "gt_u", "le_s", "le_u", "ge_s", "ge_u"):
            cmps.append(f"({ty}.{op} ({ty}.const 5) (local.get $x))")
            cmps.append(f"({ty}.{op} (local.get $x) (local.get $x))")
            cmps.append(f"(i32.eqz ({ty}.{op} ({ty}.const -1) (local.get $y)))")
        for k, e in enumerate(exprs):
            n = f"canon_{ty}_e{k}"
            funcs.append(f'(func (export "{n}") (param $x {ty}) (param $y {ty}) (result {ty}) {e})')
            for a in vals:
                calls.append((n, [a, vals[(vals.index(a) * 5 + 3) % len(vals)]], None))
        for k, c in enumerate(cmps):
            n = f"canon_{ty}_c{k}"
            funcs.append(f'''(func (export "{n}") (param $x {ty}) (param $y {ty}) (result i32)
        (local $r i32)
        (if {c} (then) (else (local.set $r (i32.const 10))))
        (i32.add (local.get $r) (i32.add (i32.mul {c} (i32.const 100)) (select (i32.const 3) (i32.const 4) {c}))))''')
            for a in vals:
                calls.append((n, [a, vals[(vals.index(a) * 7 + 1) % len(vals)]], None))
    # Conversions and sign-extension pairs.
    for k, e in enumerate([
            "(i64.extend_i32_s (i32.wrap_i64 (i64.extend_i32_s (local.get $a))))",
            "(i64.extend_i32_u (i32.wrap_i64 (i64.extend_i32_u (local.get $a))))",
            "(i64.extend_i32_u (i32.extend8_s (i32.extend16_s (local.get $a))))",
            "(i64.extend_i32_u (i32.extend16_s (i32.extend8_s (local.get $a))))",
            "(i64.extend_i32_u (i32.extend16_s (i32.extend16_s (local.get $a))))",
            "(i64.extend32_s (i64.extend8_s (local.get $b)))",
            "(i64.extend16_s (i64.extend32_s (local.get $b)))",
            "(i64.extend8_s (i64.extend16_s (local.get $b)))",
            "(i64.extend_i32_u (i32.eqz (i32.eqz (local.get $a))))",
            "(i64.extend_i32_u (i32.eqz (i32.eqz (i32.eqz (local.get $a)))))",
            "(i64.extend_i32_u (i32.eqz (i64.eqz (local.get $b))))",
            "(i64.extend_i32_u (i32.eqz (i32.eqz (i64.ne (local.get $b) (i64.const 0)))))",
            "(i64.extend_i32_u (select (local.get $a) (local.get $a) (local.get $a)))",
            "(i64.extend_i32_u (select (i32.const 7) (local.get $a) (i32.or (i32.const 2) (i32.const 1))))",
            "(i64.extend_i32_u (select (i32.const 7) (local.get $a) (i32.eqz (local.get $a))))",
            "(i64.extend_i32_u (i32.clz (i32.const 0x00F00000)))"]):
        n = f"canon_conv{k}"
        funcs.append(f'(func (export "{n}") (param $a i32) (param $b i64) (result i64) {e})')
        for a, b in zip(i32v, i64v + i64v):
            calls.append((n, [a, b], None))
    # Branch conditions: eqz, ne 0, eq 0, an i64 compare with only high bits
    # set, constant conditions, empty arms, else-only ifs and br_if chains.
    funcs.append("""(func (export "canon_br") (param $x i32) (param $y i64) (result i32)
        (local $r i32)
        (block $a (br_if $a (i32.eqz (local.get $x))) (local.set $r (i32.const 1)))
        (block $b (br_if $b (i32.ne (local.get $x) (i32.const 0))) (local.set $r (i32.add (local.get $r) (i32.const 2))))
        (block $c (br_if $c (i32.eq (i32.const 0) (local.get $x))) (local.set $r (i32.add (local.get $r) (i32.const 4))))
        (block $d (br_if $d (i64.ne (local.get $y) (i64.const 0))) (local.set $r (i32.add (local.get $r) (i32.const 8))))
        (block $e (br_if $e (i64.eq (local.get $y) (i64.const 0))) (local.set $r (i32.add (local.get $r) (i32.const 16))))
        (if (i32.eqz (i32.eqz (local.get $x))) (then) (else (local.set $r (i32.add (local.get $r) (i32.const 32)))))
        (if (i32.const 0) (then (local.set $r (i32.const 999))))
        (if (i32.xor (i32.const 6) (i32.const 6)) (then (local.set $r (i32.const 998))) (else (local.set $r (i32.add (local.get $r) (i32.const 64)))))
        (block $f (br_if $f (i32.sub (i32.const 3) (i32.const 3))) (local.set $r (i32.add (local.get $r) (i32.const 128))))
        (if (i32.wrap_i64 (local.get $y)) (then (local.set $r (i32.add (local.get $r) (i32.const 256)))))
        (if (i32.eqz (i64.eqz (local.get $y))) (then (local.set $r (i32.add (local.get $r) (i32.const 512)))))
        (if (i32.eq (local.get $x) (i32.const 5)) (then) (else (block $g (br_if $g (i32.lt_u (local.get $x) (i32.const 3))) (local.set $r (i32.add (local.get $r) (i32.const 1024))))))
        (local.get $r))""")
    for a in i32v:
        for b in (0, 1, 0x100000000, 0xFFFFFFFF00000000, M64):
            calls.append(("canon_br", [a, b], None))
    # Loops: a lexer-style latch reached by a conditional edge, a compare
    # loop whose continuation is an empty then-arm, a counted loop whose
    # induction steps by subtracting -1, and a loop that starts with an
    # inlined call (the call site block is empty).
    funcs.append("""(func $tiny (result i32) (nop) (i32.const 3))""")
    funcs.append("""(func $movey (param $p i32) (param $q i32) (result i32)
        (local $a i32) (local $b i32) (local $c i32) (local $d i32)
        """ + " ".join(f"(local.set $a (local.get $p)) (local.set $b (i32.xor (i32.const {k * 977}) (i32.const {k * 977}))) "
                       f"(local.set $c (i32.sub (local.get $a) (i32.const -{k}))) (local.set $d (i32.add (local.get $d) (local.get $c))) "
                       f"(local.set $p (i32.add (local.get $b) (local.get $a)))" for k in range(1, 26)) + """
        (i32.add (local.get $d) (local.get $q)))""")
    funcs.append("""(func (export "canon_loops") (param $n i32) (param $s i32) (result i32)
        (local $i i32) (local $w i32) (local $cnt i32) (local $j i32) (local $acc i32) (local $t i32)
        (block $done (loop $l
          (br_if $done (i32.ge_s (local.get $i) (local.get $n)))
          (local.set $t (i32.and (i32.load8_u (i32.and (local.get $i) (i32.const 1023))) (i32.const 3)))
          (if (i32.eqz (i32.eqz (local.get $t)))
            (then (if (i32.eqz (local.get $w)) (then (local.set $w (i32.const 1)) (local.set $cnt (i32.sub (local.get $cnt) (i32.const -1))))))
            (else (local.set $w (i32.const 0))))
          (local.set $i (i32.add (i32.const 1) (local.get $i)))
          (br $l)))
        (local.set $j (i32.const 0))
        (block $out (loop $m
          (if (i32.eq (i32.load8_u (local.get $j)) (i32.load8_u (i32.add (local.get $j) (i32.const 512))))
            (then) (else (br $out)))
          (local.set $j (i32.sub (local.get $j) (i32.const -1)))
          (br_if $m (i32.ne (local.get $j) (i32.const 300)))))
        (local.set $i (i32.const 0))
        (block $x (loop $y
          (br_if $x (i32.ge_u (local.get $i) (i32.const 3)))
          (local.set $acc (i32.add (local.get $acc) (i32.div_s (i32.rem_s (call $tiny) (i32.or (i32.const 1) (i32.const 1))) (i32.or (i32.const 1) (i32.const 1)))))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $y)))
        (local.set $i (i32.const 0))
        (block $z (loop $v
          (br_if $z (i32.ge_u (local.get $i) (local.get $n)))
          (local.set $acc (i32.add (local.get $acc) (call $movey (local.get $i) (local.get $s))))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $v)))
        (i32.add (i32.mul (local.get $cnt) (i32.const 100000)) (i32.add (i32.mul (local.get $j) (i32.const 1000)) (local.get $acc))))""")
    for n in (0, 1, 2, 7, 64, 333, 1000):
        for sd in (0, 9, 0xFFFFFFFF):
            calls.append(("canon_loops", [n, sd], None))
    # The smallest form: the loop body starts with the inlined call, so the
    # header's body edge reaches an empty block whose only successor is the
    # inlined entry. Forwarding that edge made the entry the rotated loop's
    # header, where the caller's counter had no phi (an endless loop).
    funcs.append("""(func (export "canon_inline_loop") (param i32) (param i32) (param i32) (result i32)
        (local i32) (local i32) (local i32) (local i32) (local i64) (local i32) (local i32) (local i32)
        (local.set 8 (i32.const 0))
        (block $x (loop $l
          (br_if $x (i32.ge_u (local.get 8) (i32.const 3)))
          (local.set 4 (i32.div_s (i32.rem_s (call $tiny) (i32.or (i32.extend16_s (select (i32.const 1) (i32.const 1) (i32.const 1))) (i32.const 1)))
                                  (i32.or (i32.const 1) (i32.const 1))))
          (local.set 8 (i32.add (local.get 8) (i32.const 1)))
          (br $l)))
        (i32.add (local.get 8) (local.get 4)))""")
    for a in (0, 1, 0x80000000):
        calls.append(("canon_inline_loop", [a, a, 109], None))
    data = "".join("\\%02x" % ((k * 37 + (k >> 3)) & 255 if k % 5 else 0) for k in range(512))
    data += "".join("\\%02x" % ((k * 37 + (k >> 3)) & 255 if k % 5 else 0) for k in range(200)) + "\\01"
    wat = "(module (memory 1) (data (i32.const 0) \"" + data + "\")\n" + "\n".join(funcs) + ")"
    return wat, calls


def adv_eqz_cmp():
    # eqz of an integer comparison folds to the negated comparison, for every
    # i32/i64 predicate, as a value, a branch, a select, a double eqz and the
    # exit test of a counted loop. FP comparisons must not fold (NaN makes
    # eqz(lt) differ from ge), and neither must eqz of a non-comparison.
    funcs = []
    calls = []
    i32v = [0, 1, 2, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF]
    i64v = [0, 1, 0xFFFFFFFF, 0x100000000, (1 << 63) - 1, 1 << 63, M64]
    for ty, vals in (("i32", i32v), ("i64", i64v)):
        for op in ("eq", "ne", "lt_s", "lt_u", "gt_s", "gt_u", "le_s", "le_u", "ge_s", "ge_u"):
            n = f"{ty}_{op}"
            c = f"({ty}.{op} (local.get $a) (local.get $b))"
            funcs.append(f"""(func (export "{n}") (param $a {ty}) (param $b {ty}) (result i32)
        (local $r i32)
        (if (i32.eqz {c}) (then (local.set $r (i32.const 100))) (else (local.set $r (i32.const 7))))
        (i32.add (local.get $r)
          (i32.add (i32.mul (i32.eqz {c}) (i32.const 1000))
            (i32.add (select (i32.const 20) (i32.const 30) (i32.eqz {c}))
                     (i32.mul (i32.eqz (i32.eqz {c})) (i32.const 3))))))""")
            for a in vals:
                for b in vals[::2] + [a]:
                    calls.append((n, [a, b], None))
    for ty in ("f32", "f64"):
        for op in ("eq", "ne", "lt", "gt", "le", "ge"):
            n = f"{ty}_{op}"
            c = f"({ty}.{op} (local.get $a) (local.get $b))"
            funcs.append(f"""(func (export "{n}") (param $a {ty}) (param $b {ty}) (result i32)
        (if (result i32) (i32.eqz {c}) (then (i32.add (i32.const 50) (i32.eqz {c}))) (else (i32.eqz {c}))))""")
    fp = {"f32": [0, 0x3F800000, 0x7FC00000, 0xFF800000, 0x80000000],
          "f64": [0, 0x3FF0000000000000, 0x7FF8000000000000, 0xFFF0000000000000, 1 << 63]}
    for ty, vals in fp.items():
        for op in ("eq", "ne", "lt", "gt", "le", "ge"):
            for a in vals:
                for b in vals:
                    calls.append((f"{ty}_{op}", [a, b], None))
    # Byte copy whose exit test is eqz(eq), with either step direction.
    funcs.append("""(func (export "move") (param $d i32) (param $s i32) (param $n i32) (result i32)
        (local $i i32) (local $step i32) (local $end i32) (local $h i32)
        (if (i32.gt_u (local.get $d) (local.get $s))
          (then (local.set $i (i32.sub (local.get $n) (i32.const 1)))
                (local.set $step (i32.const -1)) (local.set $end (i32.const -1)))
          (else (local.set $step (i32.const 1)) (local.set $end (local.get $n))))
        (loop $l
          (if (i32.eqz (i32.eq (local.get $i) (local.get $end)))
            (then (i32.store8 (i32.add (local.get $d) (local.get $i))
                    (i32.load8_u (i32.add (local.get $s) (local.get $i))))
                  (local.set $i (i32.add (local.get $i) (local.get $step)))
                  (br $l))))
        (local.set $i (i32.const 0))
        (block $x (loop $m
          (br_if $x (i32.eqz (i32.lt_u (local.get $i) (i32.const 64))))
          (local.set $h (i32.add (i32.mul (local.get $h) (i32.const 31)) (i32.load8_u (local.get $i))))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $m)))
        (local.get $h))
      (func (export "notcmp") (param $a i32) (result i32)
        (i32.add (i32.eqz (i32.and (local.get $a) (i32.const 6))) (i32.eqz (i32.sub (local.get $a) (i32.const 1)))))""")
    data = "".join("\\%02x" % ((k * 37 + 11) & 255) for k in range(64))
    wat = f"""(module (memory 1) (data (i32.const 0) "{data}")
      {chr(10).join(funcs)})"""
    for d, s, n in ((0, 8, 20), (8, 0, 20), (3, 3, 5), (10, 0, 0), (0, 1, 63), (1, 0, 63), (40, 2, 24), (2, 40, 24)):
        calls.append(("move", [d, s, n], None))
    for a in (0, 1, 2, 6, 7, 8, 0xFFFFFFFF):
        calls.append(("notcmp", [a], None))
    return wat, calls


def adv_arm_control():
    """Duplicated latches, shared exit phis and private recursive entries."""
    calls = []
    funcs = ["""(func (export "bounds") (param $x i32) (param $lo i32) (param $hi i32) (result i32)
      (loop $again
        (if (i32.and (local.get $x) (i32.const 4))
          (then (local.set $lo (i32.add (local.get $lo) (i32.const 1))))
          (else (local.set $hi (i32.sub (local.get $hi) (i32.const 1)))))
        (local.set $x (i32.rotl (local.get $x) (i32.const 1)))
        (br_if $again (i32.lt_s (local.get $lo) (local.get $hi))))
      (i32.xor (local.get $lo) (local.get $x)))""",
      """(func (export "guard") (param $n i32) (param $addr i32) (result i32) (local $r i32)
        (loop $l
          (if (i32.and (local.get $n) (i32.const 2))
            (then (local.set $r (i32.load (local.get $addr))))
            (else (local.set $r (i32.add (local.get $r) (i32.const 1)))))
          (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
        (local.get $r))"""]
    for n in (1, 2, 3, 7, 32):
        calls += [("bounds", [x, 0, n], None) for x in (0, 4, 0xDEADBEEF, M32)]
        calls += [("guard", [n, addr], None) for addr in (0, 65535)]
    for ty in ("i32", "i64"):
        name = "fold_" + ty
        funcs.append(f"""(func (export "{name}") (param $x {ty}) (param $n i32) (result {ty})
          (loop $l
            (if (i32.and (local.get $n) (i32.const 5))
              (then (local.set $x ({ty}.xor ({ty}.shr_u (local.get $x) ({ty}.const 3)) ({ty}.const 89))))
              (else (local.set $x ({ty}.shr_u (local.get $x) ({ty}.const 3)))))
            (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
          (select ({ty}.xor (local.get $x) ({ty}.const -1)) (local.get $x)
                  (i32.eqz (local.get $n))))""")
        calls += [(name, [x, n], None) for x in (0, 5, M32) for n in (1, 2, 15)]
    # A store may alias the preceding load after control-flow repair.
    # A later load must see the stored value, including on a back edge.
    funcs.append("""(func (export "reload") (param $n i32) (param $p i32) (param $q i32) (result i32)
      (local $v i32) (local $sum i32)
      (loop $l
        (local.set $v (i32.load (local.get $p)))
        (if (i32.and (local.get $v) (i32.const 1))
          (then (local.set $v (i32.xor (i32.shr_u (local.get $v) (i32.const 3)) (i32.const 11))))
          (else (local.set $v (i32.shr_u (local.get $v) (i32.const 3)))))
        (i32.store (local.get $q) (i32.add (local.get $v) (local.get $n)))
        (local.set $sum (i32.add (local.get $sum) (i32.load (local.get $p))))
        (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
      (local.get $sum))""")
    calls += [("reload", [n, 4, q], None) for n in (2, 7, 19) for q in (3, 4, 8)]
    # Both calls target self. Only the last is in tail position. The
    # first child returns before the second and must restore the parent.
    for size in (4, 24):
        name = f"tree{size}"
        funcs.append(f"""(func ${name} (export "{name}") (param $n i32) (param $x i32)
          (local $t i32) (local {'i32 ' * (size - 3)})
          (if (local.get $t) (then unreachable))
          (local.set $t (i32.add (local.get $x) (i32.const 1)))
          (i32.store (i32.const 0) (i32.xor (i32.load (i32.const 0)) (local.get $t)))
          (if (i32.eqz (local.get $n)) (then return))
          (if (i32.and (local.get $n) (i32.const 1))
            (then (call ${name} (i32.const 0) (local.get $t))))
          (if (local.get $n)
            (then (call ${name} (i32.sub (local.get $n) (i32.const 1)) (local.get $t)))))""")
        calls += [(name, [n, 99], None) for n in (0, 1, 3, *value_edges(682), *DEPTHS)]
    return "(module (memory 1) " + " ".join(funcs) + ")", calls


def adv_arm64_fusion():
    # Shifted compare operands, constant select arms and paired stores.
    # Every body sits in a loop so Tier-2 compiles it.
    funcs = []
    calls = []
    shifts = (("shl", (0, 1, 31, 32, 33)), ("shr_u", (0, 1, 31, 32, 33)), ("shr_s", (0, 1, 31, 32, 33)))
    conds = ("lt_s", "lt_u", "gt_s", "gt_u", "le_s", "ge_u", "eq", "ne")
    n = 0
    for ty, mul in (("i32", 1), ("i64", 2)):
        for sh, amts in shifts:
            for amt in amts:
                a = amt * mul if amt < 32 else amt + (32 if ty == "i64" else 0)
                for side in (0, 1):
                    cond = conds[n % len(conds)]
                    shv = f"({ty}.{sh} (local.get $y) ({ty}.const {a}))"
                    lhs, rhs = ("(local.get $x)", shv) if side == 0 else (shv, "(local.get $x)")
                    load = "i64.load" if ty == "i64" else "i32.load"
                    wrap = "i32.wrap_i64" if ty == "i64" else ""
                    cmpv = f"({ty}.{cond} {lhs} {rhs})"
                    ctx = n % 4
                    if ctx == 0:
                        use = f"(if {cmpv} (then (local.set $s (i32.add (local.get $s) (i32.const 3)))))"
                    elif ctx == 1:
                        use = f"(local.set $s (i32.add (local.get $s) (select (i32.const 5) (i32.const 9) {cmpv})))"
                    elif ctx == 2:
                        use = f"(local.set $s (i32.xor (local.get $s) (i32.shl {cmpv} (i32.const 4))))"
                    else:
                        use = f"(if (i32.and {cmpv} ({ty}.ne (local.get $x) (local.get $y))) (then (local.set $s (i32.add (local.get $s) (i32.const 100)))))"
                    funcs.append(f"""(func (export "c{n}") (param $k i32) (result i32) (local $i i32) (local $s i32) (local $x {ty}) (local $y {ty})
        (loop $l
          (local.set $x ({load} (i32.shl (i32.and (local.get $i) (i32.const 7)) (i32.const 3))))
          (local.set $y ({load} (i32.shl (i32.and (i32.add (local.get $i) (local.get $k)) (i32.const 7)) (i32.const 3))))
          {use}
          (local.set $s (i32.add (local.get $s) (local.get $i)))
          (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (i32.const 24))))
        (local.get $s))""")
                    for k in (0, 3, 5):
                        calls.append((f"c{n}", [k], None))
                    n += 1
    m = 0
    for ty in ("i32", "i64"):
        arms = ("0", "1", "-1", "x")
        for ca in arms:
            for cb in arms:
                av = f"({ty}.const {ca})" if ca != "x" else "(local.get $x)"
                bv = f"({ty}.const {cb})" if cb != "x" else "(local.get $y)"
                load = "i64.load" if ty == "i64" else "i32.load"
                fold = "(i32.wrap_i64 (local.get $r))" if ty == "i64" else "(local.get $r)"
                funcs.append(f"""(func (export "s{m}") (param $k i32) (result i32) (local $i i32) (local $s i32) (local $x {ty}) (local $y {ty}) (local $r {ty})
        (loop $l
          (local.set $x ({load} (i32.shl (i32.and (local.get $i) (i32.const 7)) (i32.const 3))))
          (local.set $y ({load} (i32.shl (i32.and (i32.add (local.get $i) (local.get $k)) (i32.const 7)) (i32.const 3))))
          (local.set $r (select {av} {bv} ({ty}.lt_s (local.get $x) (local.get $y))))
          (local.set $s (i32.add (i32.rotl (local.get $s) (i32.const 3)) {fold}))
          (local.set $r (select {av} {bv} (i32.and (local.get $i) (i32.const 1))))
          (local.set $s (i32.xor (local.get $s) {fold}))
          (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (i32.const 20))))
        (local.get $s))""")
                for k in (0, 2):
                    calls.append((f"s{m}", [k], None))
                m += 1
    # x + cond / x - cond (CINC, SBC for a borrow, CSETM + ADD otherwise),
    # in a loop-carried chain like a bignum carry.
    for ci, cond in enumerate(("lt_u", "gt_u", "le_u", "ge_u", "lt_s", "gt_s", "eq", "ne", "eqz")):
        for kind in ("add", "addl", "sub"):
            for ty in ("i32", "i64"):
                if cond == "eqz":
                    cmpv = f"({ty}.eqz (local.get $x))"
                else:
                    cmpv = f"({ty}.{cond} (local.get $x) (local.get $y))"
                if kind == "add":
                    expr = f"(i32.add (local.get $c) {cmpv})"
                elif kind == "addl":
                    expr = f"(i32.add {cmpv} (local.get $c))"
                else:
                    expr = f"(i32.sub (local.get $c) {cmpv})"
                load = "i64.load" if ty == "i64" else "i32.load"
                name = f"ca_{ci}_{kind}_{ty}"
                funcs.append(f"""(func (export "{name}") (param $k i32) (result i32) (local $i i32) (local $c i32) (local $x {ty}) (local $y {ty})
        (local.set $c (local.get $k))
        (loop $l
          (local.set $x ({load} (i32.shl (i32.and (local.get $i) (i32.const 7)) (i32.const 3))))
          (local.set $y ({load} (i32.shl (i32.and (i32.add (local.get $i) (local.get $k)) (i32.const 7)) (i32.const 3))))
          (local.set $c {expr})
          (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (i32.const 24))))
        (local.get $c))""")
                for k in (0, 1, 3, -1):
                    calls.append((name, [k & 0xFFFFFFFF], None))
    # wrap(x >> k) as one UBFM, and a wrapped i64 read as a W operand.
    for op in ("shr_u", "shr_s"):
        for amt in (0, 1, 5, 31, 32, 33, 40, 63, 64, 95):
            name = f"wr_{op}_{amt}"
            funcs.append(f"""(func (export "{name}") (param $k i32) (result i32) (local $i i32) (local $s i32) (local $x i64)
        (loop $l
          (local.set $x (i64.load (i32.shl (i32.and (i32.add (local.get $i) (local.get $k)) (i32.const 7)) (i32.const 3))))
          (local.set $s (i32.add (local.get $s) (i32.wrap_i64 (i64.{op} (local.get $x) (i64.const {amt})))))
          (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (i32.const 16))))
        (local.get $s))""")
            for k in (0, 3):
                calls.append((name, [k], None))
    for op in ("add", "sub", "and", "or", "xor"):
        for side in (0, 1):
            name = f"ww_{op}_{side}"
            wv = "(i32.wrap_i64 (i64.mul (local.get $x) (i64.extend_i32_u (local.get $s))))"
            expr = f"(i32.{op} {wv} (local.get $s))" if side == 0 else f"(i32.{op} (local.get $s) {wv})"
            funcs.append(f"""(func (export "{name}") (param $k i32) (result i32) (local $i i32) (local $s i32) (local $x i64)
        (local.set $s (i32.or (local.get $k) (i32.const 1)))
        (loop $l
          (local.set $x (i64.load (i32.shl (i32.and (local.get $i) (i32.const 7)) (i32.const 3))))
          (local.set $s (i32.add {expr} (i32.const 0x9E3779B9)))
          (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (i32.const 16))))
        (local.get $s))""")
            for k in (0, 7, -2):
                calls.append((name, [k & 0xFFFFFFFF], None))
    # A latch that rotates loop-carried values while the exit falls through.
    funcs.append("""(func (export "latch") (param $n i32) (result i32) (local $a i32) (local $b i32) (local $c i32) (local $d i32) (local $t i32)
        (local.set $a (i32.const 1)) (local.set $b (i32.const 2)) (local.set $c (i32.const 3)) (local.set $d (local.get $n))
        (block $out
          (loop $l
            (local.set $t (i32.add (i32.rotl (local.get $a) (i32.const 5)) (local.get $d)))
            (local.set $d (local.get $c)) (local.set $c (local.get $b)) (local.set $b (local.get $a)) (local.set $a (local.get $t))
            (br_if $out (i32.eqz (local.get $n)))
            (local.set $n (i32.sub (local.get $n) (i32.const 1)))
            (br_if $l (i32.ne (local.get $n) (i32.const 0)))))
        (i32.xor (i32.xor (local.get $a) (local.get $b)) (i32.xor (local.get $c) (local.get $d))))""")
    for n in (0, 1, 2, 3, 17, 100):
        calls.append(("latch", [n], None))
    # Adjacent stores through one base near the end of memory: a pair may
    # only form when an earlier access already proved both addressable.
    for name, body in (
        ("pd", "(i32.store offset=4 (local.get $p) (local.get $i)) (i32.store (local.get $p) (i32.const 77))"),
        ("pa", "(i32.store (local.get $p) (local.get $i)) (i32.store offset=4 (local.get $p) (i32.const 77))"),
        ("pq", "(i64.store (local.get $p) (i64.extend_i32_u (local.get $i))) (i64.store offset=8 (local.get $p) (i64.const -1))"),
        ("pp", "(local.set $s (i32.add (local.get $s) (i32.load offset=12 (local.get $p)))) "
               "(i32.store (local.get $p) (local.get $i)) (i32.store offset=4 (local.get $p) (i32.const 77)) "
               "(i32.store offset=8 (local.get $p) (local.get $s))"),
        ("pr", "(i32.store offset=8 (local.get $p) (local.get $i)) (i32.store offset=4 (local.get $p) (i32.const 5)) "
               "(i32.store (local.get $p) (i32.const 6))")):
        funcs.append(f"""(func (export "{name}") (param $p i32) (param $n i32) (result i32) (local $i i32) (local $s i32)
        (loop $l
          {body}
          (local.set $p (i32.add (local.get $p) (i32.const 16)))
          (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (local.get $n))))
        (local.get $s))""")
        for pv, nv in ((256, 3), (65536 - 48, 3), (65536 - 44, 3), (65536 - 40, 3), (65536 - 36, 3), (65536 - 8, 1), (65536 - 4, 1), (0xFFFFFFFC, 1)):
            calls.append((name, [pv, nv], None))
    wat = r"""(module (memory 1)
      (data (i32.const 0) "\ff\ff\ff\7f\00\00\00\80\01\00\00\00\ff\ff\ff\ff\00\00\00\80\ff\ff\ff\7f\05\00\00\00\00\00\00\00\fe\ff\ff\ff\ff\ff\ff\ff\00\00\01\00\00\00\00\40\80\00\00\00\00\00\00\00\33\33\33\33\cc\cc\cc\cc")
      """ + "\n".join(funcs) + ")"
    return wat, calls


def adv_unique_table():
    wat = """(module
      (type $t (func (param i64) (result i64)))
      (table 4 funcref) (elem (i32.const 1) $wrong $target)
      (func $wrong (result i32) i32.const 42)
      (func $target (type $t) local.get 0 i64.const 7 i64.mul)
      (func (export "dispatch") (param i32 i64) (result i64)
        local.get 1 local.get 1 local.get 0 call_indirect (type $t) i64.add))"""
    return wat, [("dispatch", [i, M64], status) for i, status in
                 ((0, 9), (1, 10), (2, 0), (3, 9), (4, 8), (0xffffffff, 8), (0x100000002, 0))]


def adv_typed_table():
    """Several targets of the same mixed signature and a wrong-type slot."""
    wat = """(module
      (type $s (func (param f64 i32 f32 i64) (result i64 f32 f64 i32)))
      (table 6 funcref) (elem (i32.const 1) $a $b $c $a)
      (func $a (type $s) local.get 3 local.get 2 local.get 0 local.get 1)
      (func $b (type $s) local.get 3 i64.const -3 i64.xor local.get 2 f32.neg
        local.get 0 f64.neg local.get 1 i32.const 1 i32.add)
      (func $c (result f64) f64.const 0)
      (func (export "indirect") (param i32 f64 i32 f32 i64) (result i64 f32 f64 i32)
        local.get 1 local.get 2 local.get 3 local.get 4 local.get 0 call_indirect (type $s)))"""
    return wat, [("indirect", [k, a, M32, b, 0x123456789ABCDEF0], expected)
                 for k, expected in ((0, 9), (1, 0), (2, 0), (3, 10), (4, 0), (5, 9), (6, 8), (M32, 8))
                 for a, b in ((0, 0), (0x7FF0000000000012, 0x7F800001), (1 << 63, 0x80000000))]


def adv_changed_table():
    wat = """(module
      (type $t (func (result i32)))
      (table 1 2 funcref) (elem (i32.const 0) $a) (elem declare func $b)
      (func $a (type $t) i32.const 1)
      (func $b (type $t) i32.const 2)
      (func $change i32.const 0 ref.func $b table.set 0
        ref.func $a i32.const 1 table.grow 0 drop)
      (func (export "changed") (param i32) (result i32)
        call $change local.get 0 call_indirect (type $t)))"""
    return wat, [("changed", [i], 0) for i in (0, 1)]


def adv_guarded_dispatch():
    """Immutable-table call_indirect inside loops: guarded inlining of one
    slot, direct-call chains for two and three slots, multi-value FP results
    on every path, a non-inlinable slot that dispatches again, recursion
    through the table, and every trap (null, wrong type, out of bounds),
    including traps after some iterations have already written memory."""
    wat = r"""(module (memory 1)
      (type $u (func (param i32) (result i32)))
      (type $p (func (param i32 i32) (result i32)))
      (type $q (func (param i64) (result i64)))
      (type $m (func (param f64 i32) (result f32 i64 f64 i32)))
      (type $w (func (result i32)))
      (table 16 funcref)
      (elem (i32.const 1) $u1 $p1 $w1 $q1 $p2 $q2 $q3 $m1 $m2 $rec)
      (func $u1 (type $u) local.get 0 i32.const 3 i32.mul i32.const 1 i32.add)
      (func $p1 (type $p) local.get 0 local.get 1 i32.sub)
      (func $p2 (type $p) local.get 0 local.get 1 i32.const 1 call_indirect (type $u) i32.xor)
      (func $w1 (type $w) i32.const 99)
      (func $q1 (type $q) local.get 0 i64.const 5 i64.add)
      (func $q2 (type $q) local.get 0 i64.const 7 i64.mul)
      (func $q3 (type $q) local.get 0 i64.const 3 i64.rotl)
      (func $m1 (type $m) local.get 1 f32.convert_i32_s local.get 1 i64.extend_i32_s
        local.get 0 f64.neg local.get 1 i32.const 1 i32.add)
      (func $m2 (type $m) f32.const -0 i64.const -1 local.get 0 local.get 1 i32.const 2 i32.mul)
      (func $rec (type $u) (if (result i32) (i32.le_u (local.get 0) (i32.const 1)) (then (local.get 0))
        (else (i32.add (call_indirect (type $u) (i32.sub (local.get 0) (i32.const 1)) (i32.const 10))
                       (call_indirect (type $u) (i32.sub (local.get 0) (i32.const 2)) (i32.const 1))))))
      (func (export "u_loop") (param $n i32) (param $k i32) (param $step i32) (result i32) (local $i i32) (local $s i32)
        (loop $l
          (local.set $s (i32.add (local.get $s) (call_indirect (type $u) (i32.add (local.get $i) (local.get $s))
            (i32.add (local.get $k) (i32.mul (local.get $i) (local.get $step))))))
          (i32.store (i32.shl (i32.and (local.get $i) (i32.const 63)) (i32.const 2)) (local.get $s))
          (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (local.get $n))))
        local.get $s)
      (func (export "p_loop") (param $n i32) (param $k i32) (param $step i32) (result i32) (local $i i32) (local $s i32)
        (loop $l
          (local.set $s (i32.add (local.get $s) (call_indirect (type $p) (local.get $i) (local.get $s)
            (i32.add (local.get $k) (i32.mul (local.get $i) (local.get $step))))))
          (i32.store offset=256 (i32.shl (i32.and (local.get $i) (i32.const 63)) (i32.const 2)) (local.get $s))
          (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (local.get $n))))
        local.get $s)
      (func (export "q_loop") (param $n i32) (param $k i32) (param $step i32) (result i64) (local $i i32) (local $s i64)
        (local.set $s (i64.const 0x123456789))
        (loop $l
          (local.set $s (i64.xor (local.get $s) (call_indirect (type $q) (local.get $s)
            (i32.add (local.get $k) (i32.mul (local.get $i) (local.get $step))))))
          (i64.store offset=512 (i32.shl (i32.and (local.get $i) (i32.const 63)) (i32.const 3)) (local.get $s))
          (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (local.get $n))))
        local.get $s)
      (func (export "m_loop") (param $n i32) (param $k i32) (param $step i32) (param $x f64) (result i64)
        (local $i i32) (local $a f32) (local $b i64) (local $c f64) (local $d i32)
        (loop $l
          (call_indirect (type $m) (local.get $x) (local.get $i)
            (i32.add (local.get $k) (i32.mul (local.get $i) (local.get $step))))
          (local.set $d) (local.set $c) (local.set $b) (local.set $a)
          (f32.store offset=1024 (i32.shl (i32.and (local.get $i) (i32.const 15)) (i32.const 5)) (local.get $a))
          (i64.store offset=1028 (i32.shl (i32.and (local.get $i) (i32.const 15)) (i32.const 5)) (local.get $b))
          (f64.store offset=1036 (i32.shl (i32.and (local.get $i) (i32.const 15)) (i32.const 5)) (local.get $c))
          (i32.store offset=1044 (i32.shl (i32.and (local.get $i) (i32.const 15)) (i32.const 5)) (local.get $d))
          (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (local.get $n))))
        (i64.xor (i64.xor (i64.reinterpret_f64 (local.get $c)) (i64.extend_i32_u (i32.reinterpret_f32 (local.get $a))))
                 (i64.add (local.get $b) (i64.extend_i32_u (local.get $d)))))
      (func (export "const_loop") (param $n i32) (result i32) (local $i i32) (local $s i32)
        (loop $l
          (local.set $s (i32.add (local.get $s) (call_indirect (type $u) (local.get $i) (i32.sub (i32.const 3) (i32.const 2)))))
          (local.set $s (i32.add (local.get $s) (call_indirect (type $p) (local.get $s) (local.get $i) (i32.const 5))))
          (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (local.get $n))))
        local.get $s))"""
    calls = []
    for name in ("u_loop", "p_loop", "q_loop"):
        for k in list(range(0, 17)) + [M32, 0x80000000]:
            calls.append((name, [9, k, 0], None))
        for k, step in ((1, 1), (2, 3), (4, 1), (5, 2), (6, 1), (2, 1), (5, M32), (7, M32)):
            calls.append((name, [12, k, step], None))
    for k in list(range(0, 12)) + [M32]:
        for x in (0, 0x7FF0000000000012, 1 << 63):
            calls.append(("m_loop", [5, k, 0, x], None))
    for k, step in ((8, 1), (9, M32), (8, 0)):
        calls.append(("m_loop", [4, k, step, 0x3FF8000000000000], None))
    calls += [("const_loop", [n], None) for n in (1, 7)]
    return wat, calls


def adv_mutable_dispatch():
    """A table written inside the loop that dispatches through it: no
    immutable-table facts may be used, before or after the write."""
    wat = r"""(module
      (type $t (func (param i32) (result i32)))
      (table 4 8 funcref) (elem (i32.const 0) $a $b) (elem declare func $c)
      (func $a (type $t) local.get 0 i32.const 1 i32.add)
      (func $b (type $t) local.get 0 i32.const 2 i32.mul)
      (func $c (type $t) local.get 0 i32.const 7 i32.xor)
      (func (export "set_loop") (param $n i32) (param $k i32) (result i32) (local $i i32) (local $s i32)
        (loop $l
          (if (i32.eq (local.get $i) (i32.const 3)) (then (table.set 0 (local.get $k) (ref.func $c))))
          (local.set $s (call_indirect (type $t) (local.get $s) (i32.and (local.get $i) (i32.const 1))))
          (local.set $s (i32.add (local.get $s) (call_indirect (type $t) (local.get $i) (i32.add (local.get $i) (i32.const 0)))))
          (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (local.get $n))))
        local.get $s))"""
    return wat, [("set_loop", [n, k], None) for n in (3, 4, 6, 7) for k in (0, 1, 3, 4)]


def adv_flag_shift():
    funcs, calls = [], []
    for bits in (32, 64):
        t = f"i{bits}"
        mask = (1 << bits) - 1
        vectors = [(0, 0), (mask, 1), (mask, mask), (0, 1), (13, 13),
                   (1, mask), (mask >> 1, 1), (0xabcdef1234567890 & mask, 12345)]
        ext = "i64.extend_i32_u" if bits == 64 else ""
        for label, body, result in (
            ("carry", f"{t}.add local.tee 2 local.get 0 {t}.lt_u", "i32"),
            ("reverse", f"{t}.add local.set 2 local.get 1 local.get 2 {t}.gt_u", "i32"),
            ("borrow", f"{t}.sub local.set 2 local.get 0 local.get 1 {t}.lt_u", "i32"),
            ("adc", f"{t}.add local.set 2 local.get 2 local.get 1 {t}.lt_u {ext} {t}.add", t),
            ("sbc", f"{t}.sub local.set 2 local.get 1 local.get 0 {t}.gt_u {ext} {t}.sub", t),
            ("alias", f"{t}.add local.tee 0 local.get 0 {t}.lt_u", "i32")):
            name = f"{label}{bits}"
            acc = "local.get 0" if label in ("adc", "sbc") else ""
            funcs.append(f'(func (export "{name}") (param {t} {t}) (result {result} {t}) '
                         f'(local {t}) {acc} local.get 0 local.get 1 {body} local.get 2)')
            calls.extend((name, list(v), 0) for v in vectors)
        for shift in ("shl", "shr_s", "shr_u", "rotl", "rotr"):
            # A deferred local must retain its old value across reassignment.
            name = f"snapshot_{shift}{bits}"
            funcs.append(f'(func (export "{name}") (param {t} {t}) (result {t}) '
                         f'local.get 0 {t}.const 3 {t}.{shift} local.get 1 local.set 0 '
                         f'local.get 0 {t}.xor)')
            calls.extend((name, list(v), 0) for v in vectors)
            for op in ("xor", "or", "and", "bic", "orn", "add", "sub"):
                name = f"{shift}_{op}{bits}"
                logic = {"bic": "and", "orn": "or"}.get(op, op)
                invert = f"{t}.const -1 {t}.xor" if op in ("bic", "orn") else ""
                funcs.append(f'(func (export "{name}") (param {t} {t}) (result {t}) '
                             f'local.get 0 local.get 1 local.get 0 {t}.xor {t}.const {bits+7} '
                             f'{t}.{shift} {invert} {t}.{logic})')
                calls.extend((name, list(v), 0) for v in vectors)
    return "(module " + " ".join(funcs) + ")", calls


def adv_ranges():
    funcs = ['(func $panic i32.const 0 i32.const 99 i32.store unreachable)']
    calls = []
    ge = "local.get 0 local.get 1 i32.ge_u"
    check = ge + " if unreachable end"
    signed = "local.get 0 i32.const 0 i32.lt_s local.get 0 local.get 1 i32.ge_s i32.or"
    for name, expr in (("signed", signed), ("reverse", signed.replace(
            "local.get 0 i32.const 0 i32.lt_s", "i32.const 0 local.get 0 i32.gt_s")),
            ("mixed", check + " " + signed)):
        funcs.append(f'(func (export "{name}") (param i32 i32) {expr} if unreachable end)')
        for bound in (0, 1, 10, 0x7fffffff, 0x80000000, M32):
            for x in (0, M32, 0x80000000, (bound-1) & M32, bound):
                calls.append((name, [x, bound], 0 if x < bound < 2**31 else "trap"))
    for name, change in (("index", "local.get 2 local.set 0"), ("bound", "local.get 2 local.set 1"),
                         ("fused", "local.get 0 local.get 2 i32.add local.set 0")):
        funcs.append(f'(func (export "{name}") (param i32 i32 i32) {check} {change} {check})')
        calls.extend([(name, [2, 4, 2], 0 if name == "index" else "trap"),
                      (name, [2, 4, 4], 0 if name == "bound" else "trap")])
    for bound in (0, 7, 0x7fffffff, 0x80000000):
        expr = signed.replace("local.get 1", f"i32.const {bound}")
        funcs.append(f'''(func (export "const{bound}") (param i32)
            block {expr} br_if 0 return end unreachable)''')
        for x in (0, (bound-1) & M32, bound, M32):
            calls.append((f"const{bound}", [x], 0 if x < bound < 2**31 else "trap"))
    funcs.append(f"""(func (export "signed_branch") (param i32 i32)
        block local.get 0 i32.const 0 i32.lt_s br_if 0
        {check} local.get 0 local.get 1 i32.ge_s br_if 0
        {check} return end call $panic unreachable)""")
    for x in (0, 1, M32):
        for bound in (0, 1, 2, M32):
            calls.append(("signed_branch", [x, bound], 0 if x < bound < 2**31 else "trap"))
    four = " ".join(f"local.get {k} i32.const 7 i32.ge_u br_if 0" for k in range(4))
    funcs.append(f"""(func (export "four") (param i32 i32 i32 i32)
        block {four} {four.replace('const 7', 'const 8')} return end call $panic unreachable)
      (func (export "join") (param i32 i32 i32)
        block local.get 2 br_if 0 {check} end {check})
      (func (export "inverted") (param i32 i32)
        local.get 0 local.get 1 i32.lt_u if {check} return end call $panic unreachable)
      (func (export "loop") (param i32 i32 i32)
        block loop {ge} br_if 1 {check}
          local.get 0 local.get 2 i32.ge_u if unreachable end
          local.get 0 i32.const 1 i32.add local.set 0 br 0 end end)""")
    calls.append(("four", [1, 2, 3, 4], 0))
    for k in range(4):
        calls.append(("four", [7 if j == k else 0 for j in range(4)], "trap"))
    for x in (0, 4, M32):
        calls.append(("inverted", [x, 4], 0 if x < 4 else "trap"))
        for flag in (0, 1):
            calls.append(("join", [x, 4, flag], 0 if x < 4 else "trap"))
    calls.extend([("loop", [4, 4, 0], 0), ("loop", [0, 8, 8], 0), ("loop", [1, 8, 7], "trap")])
    return "(module (memory 1) " + " ".join(funcs) + ")", calls


def adv_vectors():
    import struct

    funcs, calls, data = [], [], []
    counts = (0, 1, 2, 3, 4, 5, 7, 8, 17)
    for bits, fmt, nan in ((32, "f", 0x7fa12345), (64, "d", 0xfff0123412341234)):
        t, w = f"f{bits}", bits // 8
        start = bits * 64
        raw = b"".join(nan.to_bytes(w, "little") if x is None else struct.pack("<" + fmt, x)
                       for x in [1e20, 1, -1e20, 1, -0., 0., 2., -3., None, 4., -0., 8.] * 10)
        payload = "".join(f"\\{b:02x}" for b in raw)
        data.append(f'(data (i32.const {start}) "{payload}")')
        name = f"butterfly{bits}"
        funcs.append(f"""(func ${name} (export "{name}") (param $a i32) (param $b i32)
          (param $n i32) (param $tw i32) (param $stride i32)
          (local $ar {t}) (local $ai {t}) (local $br {t}) (local $bi {t})
          (local $wr {t}) (local $wi {t}) (local $u {t}) (local $v {t})
          local.get $n i32.eqz if return end
          loop
            local.get $a {t}.load local.set $ar
            local.get $a {t}.load offset={w} local.set $ai
            local.get $b {t}.load local.set $br
            local.get $b {t}.load offset={w} local.set $bi
            local.get $tw {t}.load local.set $wr
            local.get $tw {t}.load offset={w} local.set $wi
            local.get $br local.get $wr {t}.mul local.get $bi local.get $wi {t}.mul {t}.sub local.set $u
            local.get $bi local.get $wr {t}.mul local.get $br local.get $wi {t}.mul {t}.add local.set $v
            local.get $a local.get $ar local.get $u {t}.add {t}.store
            local.get $a local.get $ai local.get $v {t}.add {t}.store offset={w}
            local.get $b local.get $ar local.get $u {t}.sub {t}.neg {t}.store
            local.get $b local.get $ai local.get $v {t}.sub {t}.abs {t}.store offset={w}
            local.get $a i32.const {2*w} i32.add local.set $a
            local.get $b i32.const {2*w} i32.add local.set $b
            local.get $tw local.get $stride i32.add local.set $tw
            local.get $n i32.const 1 i32.sub local.tee $n br_if 0 end)""")
        fixed = f"fixed{bits}"
        funcs.append(funcs[-1].replace(name, fixed).replace("local.get $stride", f"i32.const {4*w}"))
        for n in counts:
            calls.append((fixed, [start, start+40*w, n, start+80*w, 0], 0))
            if n:
                calls.append((fixed, [start, start+40*w, n, 65537-(4*n-2)*w, 0], "trap"))
            for a, b, stride in [(start, start+40*w, 2*w), (start, start, 0),
                                 (start, start+w, 4*w), (65536-2*w*n, start, 2*w),
                                 (start, start+40*w, 0), (start, start+40*w, 4*w)]:
                calls.append((name, [a, b, n, start+80*w, stride], 0))
            if n:
                calls.append((name, [start, 65537-2*w*n, n, start+80*w, 2*w], "trap"))
        calls.append((name, [start, start+40*w, 7, 65536-8*w, 2*w], "trap"))
        calls.append((name, [start, start+40*w, 7, start+80*w, M32-3000], "trap"))
        series = f"series{bits}"
        funcs.append(f"""(func (export "{series}") (param $a i32) (param $b i32) (param $n i32)
          (local $u {t}) (local $v {t}) (local $tmp {t}) (local $rate {t})
          local.get $n i32.eqz if return end
          {t}.const 0.3 local.set $u {t}.const -0.1 local.set $v
          local.get $a {t}.load local.set $rate
          loop
            local.get $b local.get $a {t}.load local.get $u {t}.mul local.get $v {t}.add {t}.store
            local.get $u local.get $rate {t}.mul local.set $tmp
            local.get $v local.get $rate {t}.mul local.get $u {t}.sub local.set $u
            local.get $tmp local.get $v {t}.add local.set $v
            local.get $a i32.const {w} i32.add local.set $a
            local.get $b i32.const {w} i32.add local.set $b
            local.get $n i32.const 1 i32.sub local.tee $n br_if 0 end
          i32.const 0 local.get $u {t}.store i32.const 8 local.get $v {t}.store)""")
        for n in counts:
            for a in (start, start+8*w, start+7*w):
                for b in (a+w, start+40*w):
                    calls.append((series, [a, b, n], 0))
        # Four complex in-place streams, with an intermediate store/reload
        # and a loop-invariant sign choice. Include partial and exact aliases.
        radix = f"radix{bits}"
        names = "abcdefgh"
        temps = " ".join(f"(local ${c} {t})" for c in names)
        loads = " ".join(f"local.get {k//2} {t}.load offset={k%2*w} local.set ${c}"
                         for k, c in enumerate(names))
        stores = []
        for k, (ab, cd) in enumerate(zip(("ae", "bf", "ae", "bf", "ae", "bf", "ae", "bf"),
                                        ("cg", "dh", "dh", "cg", "cg", "dh", "dh", "cg"))):
            op = "sub" if k & 2 else "add"
            combine = "sub" if k in (3, 4, 5, 6) else "add"
            stores.append(f"""local.get {k//2} local.get ${ab[0]} local.get ${ab[1]} {t}.{op}
                local.get ${cd[0]} local.get ${cd[1]} {t}.{op} {t}.{combine} {t}.store offset={k%2*w}""")
        inc = " ".join(f"local.get {k} i32.const {2*w} i32.add local.set {k}" for k in range(4))
        funcs.append(f"""(func (export "{radix}") (param i32 i32 i32 i32 i32 i32) {temps}
            local.get 4 i32.eqz if return end loop {loads}
            local.get 0 local.get $a {t}.store
            local.get 0 {t}.load local.set $a
            local.get 5 if (result {t}) local.get $b {t}.neg else local.get $b end local.set $b
            {' '.join(stores)} {inc}
            local.get 4 i32.const 1 i32.sub local.tee 4 br_if 0 end)""")
        for n in counts:
            for flag in (0, 1):
                for dest in (start, start+w, start+108*w):
                    calls.append((radix, [start, start+36*w, start+72*w, dest, n, flag], 0))
            if n:
                calls.append((radix, [start, start+36*w, start+72*w, 65537-2*n*w, n, 0], "trap"))
        for m in (2, 3, 4):
            red = f"reduce{bits}_{m}"
            locals_ = " ".join(f"(local $s{k} {t})" for k in range(m))
            sums = " ".join(f"""local.get $s{k} local.get $p {t}.load offset={k*w}
                        {t}.const {k+1} {t}.mul {t}.add local.set $s{k}""" for k in range(m))
            save = " ".join(f"i32.const {k*w} local.get $s{k} {t}.store" for k in range(m))
            funcs.append(f"""(func (export "{red}") (param $p i32) (param $n i32) {locals_}
              local.get $n i32.eqz if return end loop {sums}
              local.get $p i32.const {w} i32.add local.set $p
              local.get $n i32.const -1 i32.add local.tee $n br_if 0 end {save})""")
            calls.extend((red, [start, n], 0) for n in counts)
    # Keep caller FP values live across a non-inlineable vector leaf.
    keep = " ".join(f"(local $v{i} f32)" for i in range(20))
    init = " ".join(f"local.get 0 f32.load offset={4*i} local.set $v{i}" for i in range(20))
    save = " ".join(f"i32.const {4*i} local.get $v{i} f32.store" for i in range(20))
    funcs.append(f"""(func (export "caller") (param i32) {keep} {init}
      local.get 0 i32.const 2208 i32.const 17 i32.const 2368 i32.const 8 call $butterfly32
      {save})""")
    calls.append(("caller", [2048], 0))
    funcs.append("""(func (export "mix") (param $a i32) (param $b i32) (param $n i32)
      (local $i i32) (local $p i32) (local $x i32) (local $y i32) (local $sum i32)
      local.get $n i32.eqz if return end loop
        local.get $a local.get $i i32.const 3 i32.shl i32.add local.tee $p i32.load local.set $x
        local.get $p i32.load offset=4 local.get $x i32.const 35 i32.shl i32.xor local.set $y
        local.get $b local.get $i i32.const 3 i32.shl i32.add local.tee $p
        local.get $y i32.const 5 i32.shr_s local.get $x i32.add i32.store
        local.get $p local.get $x i32.const 9 i32.shr_u local.get $y i32.or
        i32.const 255 i32.and i32.const 3 i32.mul local.get $x i32.sub i32.store offset=4
        local.get $sum local.get $y i32.add local.set $sum
        local.get $i i32.const 1 i32.add local.tee $i local.get $n i32.lt_u br_if 0 end
        i32.const 0 local.get $sum i32.store i32.const 4 local.get $y i32.store)""")
    for n in counts:
        for b in (2048, 2052, 8192, 65536-8*n):
            calls.append(("mix", [2048, b, n], 0))
    # Five advancing streams require a pointer beyond x0..x3. The four
    # destinations must be checked against each other as well as the input.
    writes = " ".join(f"""local.get {k} local.get $i i32.const 2 i32.shl i32.add
        local.get $x i32.const {k} i32.add i32.store""" for k in range(1, 5))
    funcs.append(f"""(func (export "scatter") (param i32 i32 i32 i32 i32 i32)
      (local $i i32) (local $x i32)
      block loop
        local.get $i local.get 5 i32.ge_u br_if 1
        local.get 0 local.get $i i32.const 2 i32.shl i32.add i32.load local.set $x
        {writes}
        local.get $i i32.const 1 i32.add local.set $i br 0 end end)""")
    # The memory accumulator is observable through both a final tee and
    # memory. An overlapping reduction cell must take the scalar path.
    funcs.append("""(func (export "cells") (param $p i32) (param $a i32) (param $b i32)
      (param $n i32) (local $x f64) (local $s f64)
      local.get $n i32.eqz if return end loop
        local.get $a local.get $p f64.load local.tee $x local.get $a f64.load f64.add f64.store
        local.get $b local.get $x local.get $x f64.mul local.get $b f64.load f64.add
        local.tee $s f64.store
        local.get $p i32.const 8 i32.add local.set $p
        local.get $n i32.const 1 i32.sub local.tee $n br_if 0 end
        i32.const 64 local.get $s f64.store)""")
    for n in counts:
        for dest in (9000, 8708, 2052, 65536-4*n):
            calls.append(("scatter", [2048, 8192, 8448, 8704, dest, n], 0))
        for a in (128, 136, 4104, 65528):
            calls.append(("cells", [4096, a, 136, n], 0))
        if n:
            calls.append(("scatter", [2048, 8192, 8448, 8704, 65537-4*n, n], "trap"))
            calls.append(("cells", [4096, 128, 65529, n], "trap"))
    return "(module (memory 1) " + " ".join(data + funcs) + ")", calls


def adv_dsp_tail():
    """Vector loops whose temporaries are dead or live after the loop, and exact FP constants.

    A temporary written in a vectorized loop needs a final scalar iteration only if its value
    can be read after the loop. Overwritten-before-read (also behind a forward branch) is dead;
    a direct read or a conditional overwrite keeps it live. NaN payloads in the data check that
    the full-vector path (no scalar tail) quiets signaling NaNs. The constant
    table mixes +-0, FMOV-immediate values, NaN payloads and more than 64 distinct literals.
    """
    import struct
    funcs, calls, data = [], [], []
    counts = (0, 1, 2, 3, 4, 5, 7, 8, 9, 16, 17)
    for bits, fmt, nan in ((32, "f", 0x7fa12345), (64, "d", 0xfff0123412341234)):
        t, w = f"f{bits}", bits // 8
        start = 4096 + bits * 128
        raw = b"".join(nan.to_bytes(w, "little") if x is None else struct.pack("<" + fmt, x)
                       for x in [1.5, -2., 1e30, None, -0., 3.25, 0.1, -7., None, 2.**-140, 6., -1e-30] * 8)
        data.append(f'(data (i32.const {start}) "{"".join(f"\\{b:02x}" for b in raw)}")')
        body = f"""loop
            local.get $a {t}.load local.set $ar
            local.get $a {t}.load offset={w} local.set $ai
            local.get $b {t}.load {t}.const 0.7071 {t}.mul
            local.get $b {t}.load offset={w} {t}.const -0.25 {t}.mul {t}.sub local.set $u
            local.get $b {t}.load offset={w} {t}.const 0.7071 {t}.mul
            local.get $b {t}.load {t}.const -0.25 {t}.mul {t}.add local.set $v
            local.get $a local.get $ar local.get $u {t}.add {t}.store
            local.get $a local.get $ai local.get $v {t}.add {t}.store offset={w}
            local.get $b local.get $ar local.get $u {t}.sub {t}.store
            local.get $b local.get $ai local.get $v {t}.sub {t}.neg {t}.store offset={w}
            local.get $a i32.const {2*w} i32.add local.set $a
            local.get $b i32.const {2*w} i32.add local.set $b
            local.get $n i32.const 1 i32.sub local.tee $n br_if 0 end"""
        save = f"""i32.const 0 local.get $u {t}.store i32.const {w} local.get $v {t}.store
            i32.const {2*w} local.get $ar {t}.store i32.const {3*w} local.get $ai {t}.store
            i32.const {4*w} local.get $a i32.store i32.const {4*w+4} local.get $b i32.store"""
        kill = f"{t}.const 1.5 local.set $u {t}.const -2.5 local.set $v {t}.const 0 local.set $ar {t}.const 9 local.set $ai"
        epilogues = {
            "dead": f"{kill} {save}",
            "jump": f"block br 0 i32.const 1 drop end {kill} {save}",
            "live": save,
            "cond": f"local.get $mode if {kill} end {save}",
        }
        for kind, epi in epilogues.items():
            name = f"tail_{kind}{bits}"
            funcs.append(f"""(func (export "{name}") (param $a i32) (param $b i32) (param $n i32) (param $mode i32)
              (local $ar {t}) (local $ai {t}) (local $u {t}) (local $v {t})
              local.get $n i32.eqz if return end
              {body}
              {epi})""")
            for n in counts:
                for a, b in ((start, start + 48*w), (start, start), (start + 2*w, start),
                             (start, start + 2*w), (start + 48*w, start + w)):
                    calls.append((name, [a, b, n, n & 1], 0))
                if n:
                    calls.append((name, [start, 65537 - 2*w*n, n, 0], "trap"))
    # Exact FP constants: every class of FP literal, stored bit-exactly, and enough
    # distinct values to overflow a 64-entry literal pool.
    consts32 = [0, 0x80000000, 0x3f800000, 0xbe000000, 0x41f80000, 0x3e000000, 0x7fc00000, 0x7fa12345,
                0xffc00001, 0x7f800000, 0xff800000, 0x00000001, 0x3f9d70a4, 0x4f000000, 0x3dcccccd]
    consts64 = [0, 0x8000000000000000, 0x3ff0000000000000, 0xc010000000000000, 0x3fe45f306dc9c883,
                0x7ff8000000000000, 0x7ff0123412341234, 0xfff8000000000001, 0x7ff0000000000000,
                0x0000000000000001, 0x4338000000000000, 0xc338000000000000, 0x3fc5555555554e6b]
    consts64 += [0x3fb0000000000000 + 0x123456789 * k for k in range(70)]
    def lit(c, wide):
        n, fmt, man = (8, "<d", 52) if wide else (4, "<f", 23)
        if (c >> man) & ((1 << (n * 8 - 1 - man)) - 1) == (1 << (n * 8 - 1 - man)) - 1 and c & ((1 << man) - 1):
            return f"{'-' if c >> (n * 8 - 1) else ''}nan:0x{c & ((1 << man) - 1):x}"
        return float.hex(struct.unpack(fmt, c.to_bytes(n, "little"))[0])
    s32 = lambda c: c - (1 << 32) if c >= 1 << 31 else c
    funcs.append('(func (export "consts32") (param i32) ' + " ".join(
        f"i32.const {k*4} i32.const {s32(c)} f32.reinterpret_i32 f32.store" for k, c in enumerate(consts32)) + ")")
    funcs.append('(func (export "lits32") (param i32) ' + " ".join(
        f"i32.const {k*4} f32.const {lit(c, False)} local.get 0 f32.convert_i32_s f32.add f32.store"
        for k, c in enumerate(consts32)) + ")")
    funcs.append('(func (export "lits64") (param i32) ' + " ".join(
        f"i32.const {k*8} f64.const {lit(c, True)} local.get 0 f64.convert_i32_s f64.mul f64.store"
        for k, c in enumerate(consts64)) + ")")
    funcs.append('(func (export "raw64") ' + " ".join(
        f"i32.const {k*8} f64.const {lit(c, True)} f64.store" for k, c in enumerate(consts64)) + ")")
    for x in (0, 1, -1, 3, 1 << 20):
        calls.append(("consts32", [x & 0xffffffff], 0))
        calls.append(("lits32", [x & 0xffffffff], 0))
        calls.append(("lits64", [x & 0xffffffff], 0))
    calls.append(("raw64", [], 0))
    return "(module (memory 1) " + " ".join(data + funcs) + ")", calls


def adv_tail_dup():
    """Forward jumps into a short loop latch (the latch is re-emitted at each jump):
    if/else arms with results, deferred locals the latch overwrites, constant arms,
    i64 latches, `br` with a carried value, and nested ends that share one join."""
    funcs, calls = [], []
    data = '(data (i32.const 0) "\\01\\7f\\80\\ff\\00\\08\\d8\\00\\dc\\41\\00\\07\\ff\\ff\\00\\d8\\12\\34")'
    # utf-like: three result arms joined by `local.set acc; i += 2; br loop`.
    funcs.append('''(func (export "arms") (param i32 i32) (result i32) (local i32 i32)
      block loop
        local.get 0 local.get 1 i32.ge_u br_if 1
        local.get 0 i32.load16_u local.tee 3 i32.const 128 i32.lt_u
        if (result i32) local.get 2 i32.const 1 i32.add
        else local.get 3 i32.const 2048 i32.lt_u
          if (result i32) local.get 2 i32.const 2 i32.add
          else local.get 3 i32.const 64512 i32.and i32.const 55296 i32.eq
            if local.get 2 i32.const 4 i32.add local.set 2 local.get 0 i32.const 4 i32.add local.set 0 br 4 end
            local.get 2 i32.const 3 i32.add
          end
        end
        local.set 2 local.get 0 i32.const 2 i32.add local.set 0 br 0
      end end local.get 2 local.get 0 i32.const 16 i32.shl i32.xor)''')
    for a, n in ((0, 0), (0, 2), (0, 16), (2, 18), (1, 17), (6, 10), (0, 64), (16, 18), (5, 4)):
        calls.append(("arms", [a, n], 0))
    # The arm result is a deferred read of a local that the latch overwrites first.
    funcs.append('''(func (export "deferred") (param i32 i32 i32) (result i32) (local i32)
      loop
        local.get 3 i32.const 1 i32.and
        if (result i32) local.get 1 else local.get 2 end
        local.set 2 local.get 1 local.get 2 i32.add local.set 1
        local.get 3 i32.const 1 i32.add local.tee 3 local.get 0 i32.lt_u br_if 0
      end
      local.get 1 local.get 2 i32.const 7 i32.rotl i32.xor)''')
    funcs.append('''(func (export "swap") (param i32 i32 i32) (result i32) (local i32)
      block loop
        local.get 3 local.get 0 i32.ge_u br_if 1
        local.get 3 i32.const 3 i32.and
        if (result i32) local.get 2 else local.get 1 i32.const 5 i32.shl end
        local.get 1 local.set 2 local.set 1 local.get 3 i32.const 1 i32.add local.set 3 br 0
      end end local.get 1 local.get 2 i32.sub)''')
    funcs.append('''(func (export "consts") (param i32 i32) (result i32) (local i32)
      block loop
        local.get 2 local.get 0 i32.ge_u br_if 1
        local.get 1 local.get 2 i32.shr_u i32.const 1 i32.and
        if (result i32) i32.const 7 else i32.const -9 end
        local.get 2 i32.const 1 i32.add local.set 2
        local.get 1 i32.xor local.set 1 br 0
      end end local.get 1)''')
    funcs.append('''(func (export "wide") (param i64 i64) (result i64) (local i64)
      block loop
        local.get 2 local.get 0 i64.ge_u br_if 1
        local.get 1 i64.const 1 i64.and i64.eqz
        if (result i64) local.get 1 i64.const 1 i64.shr_u
        else local.get 1 i64.const 3 i64.mul i64.const 1 i64.add end
        local.set 1 local.get 2 i64.const 1 i64.add local.set 2 br 0
      end end local.get 1 local.get 2 i64.const 40 i64.shl i64.or)''')
    # `br` carrying a value out of a result block straight into the latch.
    funcs.append('''(func (export "carried") (param i32 i32) (result i32) (local i32)
      block loop
        local.get 2 local.get 0 i32.ge_u br_if 1
        block (result i32)
          local.get 1 local.get 2 i32.add
          local.get 2 i32.const 2 i32.rem_u br_if 0
          drop local.get 1 i32.const 3 i32.mul
          local.get 1 i32.const 0 i32.lt_s br_if 0
          i32.const 1 i32.add
        end
        local.set 1 local.get 2 i32.const 1 i32.add local.set 2 br 0
      end end local.get 1)''')
    # A latch that also reaches a value two blocks up (unbalanced stack): no duplication.
    funcs.append('''(func (export "deep") (param i32) (result i32) (local i32 i32)
      i32.const 11
      block (result i32) loop
        local.get 1 local.get 0 i32.ge_u if local.get 2 br 2 end
        local.get 1 i32.const 1 i32.and
        if (result i32) local.get 2 i32.const 5 i32.add else local.get 2 i32.const 1 i32.shl end
        local.set 2 local.get 1 i32.const 1 i32.add local.set 1 br 0
      end unreachable end i32.add)''')
    vec3 = [(0, 0, 0), (1, 2, 3), (7, 5, -3 & M32), (33, 0x7fffffff, 1), (64, 0xdeadbeef, 0x12345678), (3, M32, M32)]
    for name in ("deferred", "swap"):
        calls.extend((name, list(v), 0) for v in vec3)
    for v in ((0, 0), (1, 1), (32, 0xa5a5a5a5), (31, M32), (17, 0x80000000)):
        calls.append(("consts", list(v), 0))
        calls.append(("carried", list(v), 0))
    for v in ((0, 27), (100, 27), (7, 1 << 62), (64, M64), (3, 0)):
        calls.append(("wide", list(v), 0))
    for v in (0, 1, 9, 40):
        calls.append(("deep", [v], 0))
    # Each again past IR_MAX_VARS, so Tier 1 (which duplicates latches) compiles it.
    pad = "(local " + "i64 " * 450 + ")"
    t1 = [re.sub(r"\(local [^)]*\)", lambda m: m.group(0) + " " + pad,
                 f.replace('(export "', '(export "t1_', 1), count=1) for f in funcs]
    calls += [("t1_" + e, a, x) for e, a, x in calls]
    return "(module (memory 1) " + data + " " + " ".join(funcs + t1) + ")", calls


def adv_dispatch():
    """Interpreter and state-machine dispatch, the shapes tail duplication copies and switch
    formation builds: a bytecode VM whose arms all jump back to one bounds-checked fetch and
    br_table (arms that trap, return or fall out of the loop), a DFA over a transition table,
    a br_table reached from two fetch sites, `while (pc < n) switch` latches, and i32
    equality chains on one key (eq / ne / eqz / bare truth tests, negative and duplicate
    constants, keys below, inside and past the range, arm results joined by phis). Every
    function again past IR_MAX_VARS so Tier 1 compiles it."""
    funcs, calls = [], []
    # Program bytes at 0..63, a stack at 256.., a 4 x 8 DFA table at 512.., input at 1024..
    prog = [(i * 5 + (i >> 3)) % 11 for i in range(64)]
    dfa = [((s * 3 + c * 5 + 1) % 4) for s in range(4) for c in range(8)]
    text = [(i * 29 + 7) & 255 for i in range(96)]
    data = ('(data (i32.const 0) "' + "".join("\\%02x" % b for b in prog) + '")'
            '(data (i32.const 512) "' + "".join("\\%02x\\00\\00\\00" % b for b in dfa) + '")'
            '(data (i32.const 1024) "' + "".join("\\%02x" % b for b in text) + '")')
    # VM: op = mem[pc & 63]; br_table over 11 opcodes (one traps, one returns, default exits).
    funcs.append(r"""(func (export "vm") (param i32 i32) (result i32) (local i32 i32 i32 i32)
      local.get 1 local.set 3
      block $out loop $next
        local.get 2 local.get 0 i32.ge_u br_if $out
        local.get 2 i32.const 63 i32.and i32.load8_u local.set 4
        local.get 2 i32.const 1 i32.add local.set 2
        block $d block $c10 block $c9 block $c8 block $c7 block $c6 block $c5 block $c4 block $c3 block $c2 block $c1 block $c0
          local.get 4 br_table $c0 $c1 $c2 $c3 $c4 $c5 $c6 $c7 $c8 $c9 $c10 $d
        end local.get 3 i32.const 3 i32.add local.set 3 br $next
        end local.get 3 i32.const 1 i32.shr_u local.set 3 br $next
        end local.get 3 local.get 2 i32.add local.set 3 br $next
        end local.get 3 i32.const 0x55 i32.xor local.set 3 br $next
        end local.get 3 i32.const 3 i32.mul local.set 3 br $next
        end local.get 3 i32.const 5 i32.rotl local.set 3 br $next
        end local.get 3 i32.const 255 i32.and i32.const 256 i32.add local.get 3 i32.store local.get 5 i32.const 1 i32.add local.set 5 br $next
        end local.get 3 i32.const 255 i32.and i32.const 256 i32.add i32.load local.get 3 i32.add local.set 3 br $next
        end local.get 3 i32.const 7 i32.and i32.eqz if local.get 3 local.get 5 i32.sub return end br $next
        end local.get 3 i32.const 0x7fffffff i32.and i32.const 0x7ffffff0 i32.gt_u if unreachable end
            local.get 3 i32.const 17 i32.add local.set 3 br $next
        end local.get 3 i32.const 9 i32.sub local.set 3 br $next
        end
      end end
      local.get 3 local.get 5 i32.const 20 i32.shl i32.xor)""")
    for n, a in ((0, 0), (1, 5), (11, 0), (64, 1), (200, 0x12345), (500, -7 & M32), (63, 0x7ffffff8), (999, 8)):
        calls.append(("vm", [n, a], 0))
    # VM with a cold bounds check on pc instead of masking: pc past 64 traps.
    funcs.append(r"""(func (export "vm_checked") (param i32 i32) (result i32) (local i32 i32 i32)
      local.get 1 local.set 3
      loop $next
        local.get 2 i32.const 64 i32.ge_u if unreachable end
        local.get 2 i32.load8_u local.set 4
        local.get 2 i32.const 1 i32.add local.set 2
        block $d block $c6 block $c5 block $c4 block $c3 block $c2 block $c1 block $c0
          local.get 4 i32.const 3 i32.sub br_table $c0 $c1 $c2 $c3 $c4 $c5 $c6 $d
        end local.get 3 i32.const 11 i32.add local.set 3 br $next
        end local.get 3 i32.const 2 i32.shl local.set 3 br $next
        end local.get 3 local.get 0 i32.add local.set 3 br $next
        end local.get 3 i32.const -3 i32.xor local.set 3 br $next
        end local.get 3 i32.const 13 i32.mul local.set 3 br $next
        end local.get 3 local.get 3 i32.const 9 i32.shr_u i32.xor local.set 3 br $next
        end local.get 3 i32.const 1 i32.sub local.set 3 br $next
        end
        local.get 3 local.get 0 i32.ge_u br_if $next
      end
      local.get 3 local.get 2 i32.const 24 i32.shl i32.or)""")
    for k, a in ((0, 0), (100, 50), (0x7fffffff, 3), (5, 1), (M32, 0x1000)):
        calls.append(("vm_checked", [k, a], None))  # small k runs pc past 64: traps
    # DFA: state = table[state][byte & 7]; br_table on state with per-state counters.
    funcs.append(r"""(func (export "dfa") (param i32 i32) (result i32) (local i32 i32 i32 i32 i32)
      block $out loop $next
        local.get 2 local.get 1 i32.ge_u br_if $out
        local.get 0 local.get 2 i32.add i32.load8_u i32.const 7 i32.and local.set 6
        local.get 2 i32.const 1 i32.add local.set 2
        local.get 3 i32.const 5 i32.shl local.get 6 i32.const 2 i32.shl i32.add i32.const 512 i32.add i32.load local.set 3
        block $s3 block $s2 block $s1 block $s0
          local.get 3 br_table $s0 $s1 $s2 $s3 $s1 $s2 $s0 $s3 $s0
        end local.get 4 i32.const 1 i32.add local.set 4 br $next
        end local.get 5 local.get 6 i32.add local.set 5 br $next
        end local.get 4 local.get 5 i32.xor local.set 4 br $next
        end local.get 5 i32.const 3 i32.mul local.set 5 br $next
      end end
      local.get 4 i32.const 16 i32.shl local.get 5 i32.const 65535 i32.and i32.or local.get 3 i32.const 28 i32.shl i32.xor)""")
    for start, n in ((1024, 0), (1024, 1), (1024, 96), (1030, 50), (1100, 20), (65530, 6)):
        calls.append(("dfa", [start, n], 0))
    calls.append(("dfa", [65535, 4], "trap"))  # reads past memory mid-loop
    # One br_table reached from two fetch sites (even / odd steps fetch differently).
    funcs.append(r"""(func (export "two_fetch") (param i32 i32) (result i32) (local i32 i32 i32)
      local.get 1 local.set 3
      block $out loop $next
        local.get 2 local.get 0 i32.ge_u br_if $out
        local.get 2 i32.const 1 i32.and
        if local.get 2 i32.const 63 i32.and i32.load8_u local.set 4
        else local.get 3 local.get 2 i32.add i32.const 15 i32.and local.set 4 end
        local.get 2 i32.const 1 i32.add local.set 2
        block $d block $c5 block $c4 block $c3 block $c2 block $c1 block $c0
          local.get 4 br_table $c0 $c1 $c2 $c3 $c4 $c5 $c0 $c1 $c2 $c3 $c4 $d
        end local.get 3 i32.const 7 i32.add local.set 3 br $next
        end local.get 3 i32.const 3 i32.rotr local.set 3 br $next
        end local.get 3 local.get 4 i32.mul local.set 3 br $next
        end local.get 3 i32.const -1 i32.xor local.set 3 br $next
        end local.get 3 local.get 2 i32.sub local.set 3 br $next
        end local.get 3 i32.const 0x9e3779b9 i32.add local.set 3 br $next
        end local.get 3 i32.const 1 i32.add local.set 3 br $next
      end end local.get 3)""")
    for n, a in ((0, 9), (1, 9), (33, 0), (300, 0xabcdef), (128, M32)):
        calls.append(("two_fetch", [n, a], 0))
    # Equality chains on one key: if-else ladders switch formation turns into tables.
    funcs.append(r"""(func (export "ladder") (param i32 i32) (result i32) (local i32 i32 i32)
      local.get 1 local.set 3
      loop $next
        local.get 2 i32.const 63 i32.and i32.load8_u local.set 4
        local.get 2 i32.const 1 i32.add local.set 2
        local.get 4 i32.eqz
        if local.get 3 i32.const 3 i32.add local.set 3
        else local.get 4 i32.const 1 i32.ne
          if i32.const 2 local.get 4 i32.ne
            if i32.const 3 local.get 4 i32.eq
              if local.get 3 i32.const 0x55 i32.xor local.set 3
              else local.get 4 i32.const 4 i32.eq
                if local.get 3 i32.const 3 i32.mul local.set 3
                else local.get 4 i32.const 5 i32.eq
                  if local.get 3 i32.const 5 i32.rotl local.set 3
                  else local.get 4 i32.const 9 i32.eq
                    if local.get 3 i32.const 9 i32.shr_s local.set 3
                    else local.get 3 local.get 4 i32.sub local.set 3 end
                  end
                end
              end
            else local.get 3 local.get 2 i32.add local.set 3 end
          else local.get 3 i32.const 1 i32.shr_u local.set 3 end
        end
        local.get 2 local.get 0 i32.lt_u br_if $next
      end local.get 3)""")
    for n, a in ((0, 1), (1, 1), (64, 0), (640, 0x5a5a), (1000, -1 & M32)):
        calls.append(("ladder", [n, a], 0))
    # Value ladders: negative and duplicate constants, a bare truth test, results via phis.
    funcs.append(r"""(func (export "values") (param i32) (result i32)
      local.get 0 i32.const -2 i32.eq if (result i32) i32.const 100
      else local.get 0 i32.const -1 i32.eq if (result i32) i32.const 101
      else local.get 0 i32.const 3 i32.eq if (result i32) i32.const 103
      else local.get 0 i32.const -2 i32.eq if (result i32) i32.const 999
      else local.get 0 i32.const 1 i32.ne if (result i32)
        local.get 0 i32.const 6 i32.eq if (result i32) i32.const 106
        else local.get 0 i32.const 4 i32.eq if (result i32) local.get 0 i32.const 7 i32.mul
        else local.get 0 if (result i32) local.get 0 i32.const 1000 i32.add else i32.const 200 end
        end end
      else i32.const 101 end end end end end)""")
    for v in (-3, -2, -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 64, 0x7fffffff, -0x80000000, 255, -256):
        calls.append(("values", [v & M32], 0))
    # Sparse and wide-span ladders stay compare chains; an i64 ladder is never a table.
    funcs.append(r"""(func (export "sparse") (param i32) (result i32)
      local.get 0 i32.const 0 i32.eq if (result i32) i32.const 1
      else local.get 0 i32.const 1000 i32.eq if (result i32) i32.const 2
      else local.get 0 i32.const 2000 i32.eq if (result i32) i32.const 3
      else local.get 0 i32.const 3000 i32.eq if (result i32) i32.const 4
      else local.get 0 i32.const 4000 i32.eq if (result i32) i32.const 5 else i32.const 6 end end end end end)""")
    funcs.append(r"""(func (export "wide_key") (param i64) (result i32)
      local.get 0 i64.const 1 i64.eq if (result i32) i32.const 1
      else local.get 0 i64.const 2 i64.eq if (result i32) i32.const 2
      else local.get 0 i64.const 3 i64.eq if (result i32) i32.const 3
      else local.get 0 i64.const 4 i64.eq if (result i32) i32.const 4
      else local.get 0 i64.const 0x100000001 i64.eq if (result i32) i32.const 5 else i32.const 0 end end end end end)""")
    for v in (0, 1000, 2000, 3000, 4000, 999, 5000, M32):
        calls.append(("sparse", [v], 0))
    for v in (0, 1, 2, 3, 4, 5, 0x100000001, 0x100000002, M64):
        calls.append(("wide_key", [v], 0))
    pad = "(local " + "i64 " * 450 + ")"
    t1 = []
    for f in funcs:
        f1 = f.replace('(export "', '(export "t1_', 1)
        if "(local " in f1:
            f1 = re.sub(r"\(local [^)]*\)", lambda m: m.group(0) + " " + pad, f1, count=1)
        else:
            f1 = re.sub(r"(\(result i32\))", lambda m: m.group(0) + " " + pad, f1, count=1)
        t1.append(f1)
    calls += [("t1_" + e, a, x) for e, a, x in calls]
    return "(module (memory 1) " + data + " " + " ".join(funcs + t1) + ")", calls


def _leb(n):
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def _sleb(n):
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if (n == 0 and not b & 0x40) or (n == -1 and b & 0x40):
            out.append(b)
            return bytes(out)
        out.append(b | 0x80)


def adv_branch_hint_module(malformed=False):
    """A module assembled byte by byte with a `metadata.code.branch_hint` section (wabt drops the
    annotation): hinted and unhinted min/max diamonds that if-conversion would otherwise turn into
    selects, a hinted escape test on a loop-carried index, a hinted br_if latch, and a hint whose
    offset is not a branch. With `malformed`, the hint offsets of one function do not increase, so
    the whole section is ignored. Returns (wasm bytes, calls)."""
    I32 = 0x7F
    funcs = []  # (export, params, results, locals, code items); ("H", v) hints the next byte
    # select-shaped diamonds: if (a <s b) a else b, hinted likely / unlikely / not at all
    for name, hint in (("min_likely", 1), ("min_unlikely", 0), ("min_plain", None)):
        code = [b"\x20\x00\x20\x01\x48"] + ([("H", hint)] if hint is not None else []) + [b"\x04\x7f\x20\x00\x05\x20\x01\x0b\x0b"]
        funcs.append((name, [I32, I32], [I32], [], code))
    # i = 0; n = 0; loop { if (mem[i] == 92) i += 2 else i += 1; n++; br_if (i <u len) } -> n
    loop = [b"\x03\x40",                                  # loop
            b"\x20\x02\x2d\x00\x00\x41" + _sleb(92) + b"\x46",  # mem8[i] == 92
            ("H", 0), b"\x04\x40",                          # if (unlikely)
            b"\x20\x02\x41\x02\x6a\x21\x02",                # i += 2
            b"\x05\x20\x02\x41\x01\x6a\x21\x02\x0b",        # else i += 1
            b"\x20\x03\x41\x01\x6a\x21\x03",                # n += 1
            b"\x20\x02\x20\x00\x49", ("H", 1), b"\x0d\x00",  # br_if 0 (i <u len), likely
            b"\x0b\x20\x03\x41\x10\x74\x20\x02\x72\x0b"]     # end; n << 16 | i
    funcs.append(("escapes", [I32, I32], [I32], [I32, I32], loop))
    # a hint on local.get (not a branch) next to an unhinted diamond
    funcs.append(("stray", [I32, I32], [I32], [], [("H", 1), b"\x20\x00\x20\x01\x4a\x04\x7f\x20\x00\x05\x20\x01\x0b\x0b"]))
    types, codes, hints = [], [], []
    for fi, (name, params, results, locs, items) in enumerate(funcs):
        sig = b"\x60" + _leb(len(params)) + bytes(params) + _leb(len(results)) + bytes(results)
        types.append(sig)
        local_bytes = _leb(len(locs)) + b"".join(b"\x01" + bytes([t]) for t in locs)
        body, fh, pending = bytearray(local_bytes), [], None
        for it in items:
            if isinstance(it, tuple):
                pending = it[1]
            else:
                if pending is not None:
                    fh.append((len(body), pending))
                    pending = None
                body += it
        codes.append(_leb(len(body)) + bytes(body))
        if fh:
            if malformed and name == "escapes":
                fh = list(reversed(fh))
            hints.append((fi, fh))
    def section(sid, payload):
        return bytes([sid]) + _leb(len(payload)) + payload
    def vec(items):
        return _leb(len(items)) + b"".join(items)
    hint_payload = b"".join(_leb(fi) + vec([_leb(off) + b"\x01" + bytes([v]) for off, v in fh]) for fi, fh in hints)
    name = b"metadata.code.branch_hint"
    custom = section(0, _leb(len(name)) + name + _leb(len(hints)) + hint_payload)
    exports = vec([_leb(len(n)) + n.encode() + b"\x00" + _leb(i) for i, (n, *_r) in enumerate(funcs)])
    data = bytes(((i * 37) % 200) if (i * 2654435761) % 23 else 92 for i in range(512))
    module = (b"\x00asm\x01\x00\x00\x00" + section(1, vec(types)) + section(3, vec([_leb(i) for i in range(len(funcs))])) +
              section(5, b"\x01\x00\x01") + section(7, exports) + custom + section(10, vec(codes)) +
              section(11, b"\x01\x00\x41\x00\x0b" + _leb(len(data)) + data))
    calls = []
    for a, b in ((0, 0), (1, 2), (2, 1), (-5 & M32, 3), (0x7FFFFFFF, 0x80000000), (M32, M32)):
        for n in ("min_likely", "min_unlikely", "min_plain", "stray"):
            calls.append((n, [a, b], 0))
    for length in (1, 2, 64, 500):
        calls.append(("escapes", [length, 0], 0))
    return module, calls


def adv_switch_bits():
    """Switch bit tests `t >u N; br_if X; 1 << t & M; br_if L; X:` over every t class:
    inside the range, past it, wrapped below zero, shift amounts >= 32, N = 0 / 31, masks
    with bit 31 set, and the same functions past IR_MAX_VARS so Tier 1 compiles them."""
    funcs, calls = [], []
    pad = "(local " + "i64 " * 450 + ")"
    for n, m, k in ((28, 268439553, 35), (31, 0x80000001, 0), (0, 1, 7), (31, 0xFFFFFFFF, 64), (9, 0x2A5, 48)):
        for tier, extra in (("", ""), ("t1_", pad)):
            name = f"{tier}bits_{n}_{m:x}"
            funcs.append(f'''(func (export "{name}") (param i32 i32) (result i32) (local i32 i32) {extra}
              block
                loop
                  block
                    block
                      local.get 0 local.get 2 i32.add i32.load8_u
                      i32.const {-k} i32.add local.tee 3
                      i32.const {n} i32.gt_u br_if 0
                      i32.const 1 local.get 3 i32.shl i32.const {m - (1 << 32) if m >= 1 << 31 else m} i32.and br_if 1
                    end
                    local.get 2 i32.const 1 i32.add local.tee 2 local.get 1 i32.lt_u br_if 1
                    i32.const -1 return
                  end
                  local.get 2 local.get 3 i32.const 8 i32.shl i32.or return
                end
              end
              i32.const -2)''')
            for start, length in ((0, 64), (5, 40), (60, 4), (0, 1), (100, 28)):
                calls.append((name, [start, length], 0))
    data = '(data (i32.const 0) "' + "".join("\\%02x" % ((i * 37 + 11) & 255) for i in range(128)) + '")'
    return "(module (memory 1) " + data + " " + " ".join(funcs) + ")", calls


def adv_exit_arms():
    """Exit arms `c; br_if S; pure; local.set x; br L; S:` (computed unconditionally, then a
    conditional csel + branch): compare and eqz conditions, i64, an exit that lands on a
    loop header, a pending read of x on the stack, exits on the first / last trip and never.
    Each again past IR_MAX_VARS so Tier 1 compiles it."""
    funcs, calls = [], []
    bodies = {
        "scan": ("(param i32 i32 i32) (result i32) (local i32)", """
          i32.const -1 local.set 3
          block loop
            block
              local.get 0 i32.load8_u local.get 2 i32.ne br_if 0
              local.get 0 i32.const -1 i32.add local.set 3 br 2
            end
            local.get 0 i32.const 1 i32.add local.tee 0 local.get 1 i32.lt_u br_if 0
          end end
          local.get 3 local.get 0 i32.const 12 i32.shl i32.xor"""),
        "eqz": ("(param i32 i32 i32) (result i32) (local i32)", """
          block loop
            block
              local.get 0 i32.load8_u local.get 2 i32.and i32.eqz br_if 0
              local.get 0 local.get 2 i32.mul local.set 3 br 2
            end
            local.get 0 i32.const 1 i32.add local.tee 0 local.get 1 i32.lt_u br_if 0
          end end
          local.get 3 local.get 0 i32.add"""),
        "pending": ("(param i32 i32 i32) (result i32) (local i32)", """
          local.get 2 local.set 3
          local.get 3
          block loop
            block
              local.get 0 i32.load8_u i32.const 7 i32.gt_u br_if 0
              local.get 3 i32.const 5 i32.rotl local.set 3 br 2
            end
            local.get 0 i32.const 1 i32.add local.tee 0 local.get 1 i32.lt_u br_if 0
          end end
          local.get 3 i32.sub"""),
        "wide": ("(param i32 i32 i32) (result i32) (local i64)", """
          block loop
            block
              local.get 0 i64.load8_u local.get 2 i64.extend_i32_u i64.lt_u br_if 0
              local.get 3 i64.const 1 i64.shl local.get 0 i64.extend_i32_u i64.or local.set 3 br 2
            end
            local.get 0 i32.const 1 i32.add local.tee 0 local.get 1 i32.lt_u br_if 0
          end end
          local.get 3 i64.const 32 i64.shr_u local.get 3 i64.xor i32.wrap_i64"""),
        "eqz_shift": ("(param i32 i32 i32) (result i32) (local i32)", """
          block loop
            block
              local.get 0 i32.load8_u local.get 2 i32.shr_u i32.eqz br_if 0
              local.get 0 local.get 2 i32.sub local.set 3 br 2
            end
            local.get 0 i32.const 1 i32.add local.tee 0 local.get 1 i32.lt_u br_if 0
          end end
          local.get 3 local.get 0 i32.add"""),
        "continue": ("(param i32 i32 i32) (result i32) (local i32)", """
          block loop
            local.get 0 local.get 1 i32.ge_u br_if 1
            local.get 3 local.get 0 i32.load8_u i32.add local.set 3
            block
              local.get 0 i32.load8_u local.get 2 i32.le_u br_if 0
              local.get 0 i32.const 2 i32.add local.set 0 br 1
            end
            local.get 0 i32.const 1 i32.add local.set 0 br 0
          end end
          local.get 3 local.get 0 i32.const 20 i32.shl i32.or"""),
        "join_br": ("(param i32 i32 i32) (result i32) (local i32)", """
          block loop
            block
              block
                local.get 0 i32.load8_u i32.const 3 i32.and i32.eqz br_if 0
                local.get 0 i32.load8_u local.get 2 i32.ne br_if 1
                local.get 0 i32.const 7 i32.mul local.set 3
              end
              br 2
            end
            local.get 0 i32.const 1 i32.add local.tee 0 local.get 1 i32.lt_u br_if 0
          end end
          local.get 3 local.get 0 i32.const 16 i32.shl i32.xor"""),
        "low_s": ("(param i32 i32 i32) (result i32) (local i32)", """
          block
            local.get 2 i32.const 9 i32.mul
            loop
              local.get 0 local.get 1 i32.ge_u br_if 1
              local.get 0 i32.const 1 i32.add local.set 0 br 0
            end
            drop
          end
          i32.const 5 local.get 0 i32.const 3 i32.shl i32.add"""),
        "restart": ("(param i32 i32 i32) (result i32) (local i32)", """
          loop
            block
              local.get 0 i32.load8_u local.get 2 i32.le_u br_if 0
              local.get 3 local.get 0 i32.add local.set 3
              local.get 0 i32.const 3 i32.add local.set 0
              local.get 0 local.get 1 i32.lt_u br_if 1
            end
            local.get 0 i32.const 1 i32.add local.tee 0 local.get 1 i32.lt_u br_if 0
          end
          local.get 3"""),
    }
    pad = "(local " + "i64 " * 450 + ")"
    for name, (sig, body) in bodies.items():
        local = re.search(r"\(local [^)]*\)", sig).group(0)
        funcs.append(f'(func (export "{name}") {sig} {body})')
        funcs.append(f'(func (export "t1_{name}") {sig.replace(local, local + " " + pad)} {body})')
        for v in ((0, 64, 0x41), (3, 40, 0), (10, 11, 255), (0, 1, 9), (60, 64, 0xD7), (5, 5, 7), (0, 64, 300)):
            calls.append((name, list(v), 0))
            calls.append(("t1_" + name, list(v), 0))
    data = '(data (i32.const 0) "' + "".join("\\%02x" % ((i * 89 + 3) & 255) for i in range(80)) + '")'
    return "(module (memory 1) " + data + " " + " ".join(funcs) + ")", calls


def adv_ir_selection():
    """Force the loop path for shift trees, including zero-count XOR near misses."""
    funcs, calls = [], []
    for size in (32, 64):
        ty = f"i{size}"
        for kind in ("or", "xor"):
            for count in (0, 7, size + 5, None):
                name = f"pair_{ty}_{kind}_{count}"
                k = "local.get 1" if count is None else f"{ty}.const {count}"
                left = f"local.get 0 {ty}.const {size} {k} {ty}.sub {ty}.shl"
                right = f"local.get 0 {k} {ty}.shr_u"
                pair = f"{right} {left}" if kind == "xor" else f"{left} {right}"
                funcs.append(f"""(func (export "{name}") (param {ty} {ty}) (result {ty})
                  (local i32) loop
                    {pair} {ty}.{kind} local.get 1 {ty}.xor local.set 0
                    local.get 2 i32.const 1 i32.add local.tee 2 i32.const 3 i32.lt_u br_if 0
                  end local.get 0)""")
                for x in (0, 1, size - 1, size, size + 1):
                    calls.append((name, [0xfedcba9876543210, x], "ok"))
        for op in ("shl", "shr_s", "shr_u", "rotl", "rotr"):
            for use in ("and", "or", "xor", "add", "sub"):
                name = f"shift_{ty}_{op}_{use}"
                inv = f"{ty}.const -1 {ty}.xor" if use in ("and", "or") else ""
                funcs.append(f"""(func (export "{name}") (param {ty} {ty}) (result {ty})
                  (local i32) loop
                    local.get 1 local.get 0 {ty}.const {size+3} {ty}.{op} {inv} {ty}.{use} local.set 0
                    local.get 2 i32.const 1 i32.add local.tee 2 i32.const 2 i32.lt_u br_if 0
                  end local.get 0)""")
                calls.append((name, [0xfedcba9876543210, 0x85967a4b], "ok"))
    return "(module " + " ".join(funcs) + ")", calls


def adv_ir_scaled():
    """Check both stages of wrap separately from widened memargs."""
    funcs, calls = [], []
    for load, store, shift, ty in (("i32.load16_u", "i32.store16", 1, "i32"),
                                   ("i32.load16_s", "i32.store16", 1, "i32"),
                                   ("i64.load16_s", "i64.store16", 1, "i64"),
                                   ("i64.load16_u", "i64.store16", 1, "i64"),
                                   ("i64.load32_s", "i64.store32", 2, "i64"),
                                   ("i64.load32_u", "i64.store32", 2, "i64"),
                                   ("i32.load", "i32.store", 2, "i32"),
                                   ("i64.load", "i64.store", 3, "i64"),
                                   ("f32.load", "f32.store", 2, "f32"),
                                   ("f64.load", "f64.store", 3, "f64")):
        for mode, idx, base, off in (
            ("zero", "local.get 0 i32.const 255 i32.and", "i32.const 0", 0),
            ("mask", "local.get 0 i32.const 255 i32.and", "i32.const 12", 5),
            ("shr", "local.get 0 i32.const 24 i32.shr_u", "local.get 1 i32.const 255 i32.and", 8),
            ("byte", "i32.const 0 i32.load8_u", "i32.const 2 i32.load16_u", 0),
            ("wrap_shift", "local.get 0", "i32.const 0", 0),
            ("wrap_add", "local.get 0 i32.const 255 i32.and", "local.get 1", 1),
            ("boundary", "local.get 0 i32.const 255 i32.and", f"i32.const {(1 << 32) - (255 << shift)}", 0),
            ("memarg", "local.get 0 i32.const 255 i32.and", "i32.const 0", M32)):
            name = load.replace(".", "_") + "_" + mode
            addr = f"{base} {idx} i32.const {shift} i32.shl i32.add"
            funcs.append(f"""(func (export "{name}") (param i32 i32) (result {ty}) (local i32)
              loop
                {addr} {ty}.const -123 {store} offset={off}
                local.get 2 i32.const 1 i32.add local.tee 2 i32.const 2 i32.lt_u br_if 0
              end {addr} {load} offset={off})""")
            for x, y in ((1 << (32-shift), 0), (255, -(255 << shift) & M32),
                         (0xffffffff00000001, (-1 << shift) & M32), (M32, 65535)):
                calls.append((name, [x, y], None))
    return '(module (memory 1) (data (i32.const 0) "\\03\\00\\10\\00") ' + " ".join(funcs) + ")", calls


def adv_copy_direction():
    """A dynamic step selects either traversal order. Retain overlapping byte dependencies."""
    funcs, calls = [], []
    for reverse in (False, True):
        name = "cmp" if reverse else "inverted"
        term = ("local.get 2 local.get 3 i32.ne" if reverse else
                "local.get 3 local.get 2 i32.eq i32.eqz")
        funcs.append(f"""(func (export "{name}") (param i32 i32 i32 i32 i32) (result i32)
            loop
              local.get 0 local.get 2 i32.add local.get 1 local.get 2 i32.add
              i32.load8_u i32.store8
              local.get 2 local.get 4 i32.add local.set 2
              {term} br_if 0
            end local.get 2)""")
        for length in (1, 15, 63, 64, 65, 71, 127, 128, 129, 327):
            for dst, src in ((2048, 16), (16, 2048), (9, 8), (8, 9), (8, 8),
                             (65503, 8), (8, 65409), (M32 - 14, 8), (4, M32 - 14)):
                for start, end, step in ((0, length, 1), (length - 1, M32, M32)):
                    calls.append((name, [dst, src, start, end, step], None))
        for start, end, step in ((0, 192, 2), (189, M32 - 2, M32 - 2), (M32 - 31, 32, 1)):
            calls.append((name, [1088, 64, start, end, step], None))
    payload = "".join(f"\\{(i * 19 + 5) & 255:02x}" for i in range(448))
    return f'(module (memory 1) (data (i32.const 0) "{payload}") ' + " ".join(funcs) + ")", calls


def adv_stride_guards():
    """Rotated fill loops, partial stores and wrapping runtime increments."""
    funcs, calls = [], []
    for rev in (False, True):
        x, y = ("2", "0") if rev else ("0", "2")
        for size, store in ((1, "i32.store8"), (2, "i32.store16"), (4, "i32.store")):
            name = f"stride_{size}_{int(rev)}"
            funcs.append(f"""(func (export "{name}") (param i32 i32 i32 i32) (result i32)
              block loop local.get 0 local.get 1 i32.ge_u br_if 1
                local.get 0 local.get 3 {store} offset=1
                local.get {x} local.get {y} i32.add local.set 0 br 0
              end end local.get 0)""")
            for start, end, step in ((1, 1, 0), (4, 8, 1), (7, 45, 3), (8, 193, 2),
                                     (1, 512, 0x80000000), (6, 35, M32), (5, 201, M32 - 2),
                                     (65520, 65536, 3), (65531, 65600, 2), (65532, M32, 1)):
                calls.append((name, [start, end, step, 0xCAFED00D], None))
    for size, store in ((1, "i32.store8"), (2, "i32.store16"), (4, "i32.store"), (8, "i64.store")):
        name = f"fill_{size}"
        ty = "i64" if size == 8 else "i32"
        funcs.append(f"""(func (export "{name}") (param i32 i32 {ty}) (result i32)
            block loop local.get 1 local.get 0 i32.le_u br_if 1
              local.get 0 local.get 2 {store}
              local.get 0 i32.const {size} i32.add local.set 0 br 0
            end end local.get 0)""")
        for start, end in ((0, 0), (0, 4), (1, 65), (3, 68), (11, 387), (65406, 65536), (65411, 65792)):
            calls.append((name, [start, end, 0xA5B6C7D8], None))
    return "(module (memory 1) " + " ".join(funcs) + ")", calls


def adv_ir_loops():
    funcs, calls = [], []
    def add(name, params, locals_, body, vectors):
        funcs.append(f'(func (export "{name}") (param {params}) (result i32) (local {locals_}) {body})')
        calls.extend((name, args, expected) for args, expected in vectors)

    add("read_header", "i32 i32", "i32 i32", """
        loop local.get 3 local.get 0 i32.load i32.add local.set 3
          local.get 2 i32.const 1 i32.add local.tee 2 local.get 1 i32.lt_u br_if 0
        end local.get 3""", [([0, 6], "ok"), ([65533, 1], "trap")])
    add("guarded", "i32 i32", "i32", """
        block loop local.get 1 i32.eqz br_if 1
          local.get 0 i32.load local.set 2 local.get 1 i32.const 1 i32.sub local.set 1 br 0
        end end local.get 2""", [([M32, 0], "ok"), ([M32, 1], "trap"), ([0, 4], "ok")])
    add("trap_order", "i32 i32", "i32", """
        loop i32.const 42 local.get 0 i32.div_u drop local.get 1 i32.load drop
          local.get 2 i32.const 1 i32.add local.tee 2 i32.const 3 i32.lt_u br_if 0
        end local.get 2""", [([0, M32], 2), ([1, M32], 4)])
    funcs.append("(func $mutate (param i32) i32.const 0 local.get 0 i32.store)")
    for mode, update in (("write", "i32.const 0 local.get 1 i32.store"), ("call", "local.get 1 call $mutate")):
        add(mode, "i32", "i32 i32", f"""
          loop i32.const 0 i32.load local.get 2 i32.add local.set 2 {update}
            local.get 1 i32.const 1 i32.add local.tee 1 local.get 0 i32.lt_u br_if 0
          end local.get 2""", [([n], "ok") for n in (1, 2, 3, 4, 9)])
    for cmp, init in (("s", 0), ("s", 2147483646), ("u", 2147483646), ("u", M32-1)):
        add(f"range_{cmp}_{init}", "i32", "i32 i32", f"""
          i32.const {init} local.set 1
          block loop local.get 1 local.get 0 i32.ge_{cmp} br_if 1
            local.get 1 i32.const 0 i32.lt_s if unreachable end
            local.get 0 i32.const 1 i32.sub local.get 1 i32.lt_s if unreachable end
            local.get 1 local.get 0 i32.ge_u if unreachable end
            local.get 1 i32.const 1 i32.add local.set 1
            local.get 2 i32.const 1 i32.add local.tee 2 i32.const 5 i32.lt_u br_if 0
          end end local.get 1""", [([n], None) for n in (0, 1, 5, 2147483647, 2147483648, 2147483649, M32)])
    # The signed comparison alone does not establish a nonnegative phi
    # if another path bypasses it and increments INT_MAX.
    add("bypass", "i32 i32", "i32", """
        loop
          local.get 2 if
            local.get 0 local.get 1 i32.lt_s if
              local.get 0 i32.const 0 i32.lt_s if unreachable end
            end
          end
          local.get 0 i32.const 1 i32.add local.set 0
          local.get 2 i32.const 1 i32.add local.tee 2 i32.const 2 i32.lt_u br_if 0
        end local.get 0""", [([2147483647, 1], "trap"), ([0, 10], "ok")])
    add("unsigned_length", "i32 i32", "i32", """
        local.get 1 i32.const 65535 i32.and local.set 1
        block loop
          local.get 0 local.get 1 i32.ge_u br_if 1
          local.get 0 i32.const 0 i32.lt_s if unreachable end
          local.get 0 local.get 1 i32.const 1 i32.sub i32.gt_s if unreachable end
          local.get 0 i32.const 1 i32.add local.set 0
          local.get 2 i32.const 1 i32.add local.tee 2 i32.const 4 i32.lt_u br_if 0
        end end local.get 0""", [([x, y], "ok") for x in (0, 1, M32) for y in (0, 1, 8, M32)])
    add("diamond", "i32 i32", "i32 i32", """
        loop local.get 2 i32.const 1 i32.and if
          local.get 3 local.get 1 i32.xor local.set 3
        else local.get 3 i32.const 7 i32.add local.set 3 end
        local.get 2 i32.const 1 i32.add local.tee 2 local.get 0 i32.lt_u br_if 0
        end local.get 3""", [([n, 41], "ok") for n in range(10)])
    add("exit_trap", "i32 i32", "i32", """
        loop local.get 2 local.get 1 i32.eq if unreachable end
        local.get 2 i32.const 1 i32.add local.tee 2 local.get 0 i32.lt_u br_if 0
        end local.get 2""", [([n, stop], "trap" if stop < n else "ok")
                              for n in range(1, 9) for stop in range(9)])
    funcs.append(f'(func $leaf (param i32) (result i32) (local {"i32 " * 40}) '
                 'local.get 0 local.get 40 i32.add i32.const 7 i32.xor)')
    for name, child in (("c", "leaf"), ("b", "c"), ("a", "b")):
        funcs.append(f"(func ${name} (param i32) (result i32) local.get 0 call ${child} i32.const 3 i32.add)")
    add("nested", "i32 i32", "i32", """
        loop local.get 1 call $a local.set 1
          local.get 2 i32.const 1 i32.add local.tee 2 local.get 0 i32.lt_u br_if 0
        end local.get 1""", [([n, M32], "ok") for n in (1, 3, 8)])
    return '(module (memory 1) (data (i32.const 0) "\\03") ' + " ".join(funcs) + ")", calls


def adv_ir_arena():
    # Exercise 13-bit table patches, including repeated destinations above block 4095.
    chain = "i32.const 1 i32.add " * 10000
    joins = "local.get 0 if local.get 1 i32.const 1 i32.add local.set 1 end " * 3800
    return f"""(module
        (func (export "long") (param i32) (result i32)
          local.get 0 {chain} local.set 0
          loop local.get 0 i32.const 1 i32.sub local.tee 0 i32.const 10000 i32.gt_u br_if 0 end local.get 0)
        (func (export "joins") (param i32) (result i32) (local i32)
          {joins}
          block block block block local.get 0 br_table 0 1 2 0 2 1 0 2 3 end
            i32.const 11 local.set 1 end
            local.get 1 i32.const 9 i32.xor local.set 1 end
            local.get 1 i32.const 7 i32.add local.set 1 end
          loop local.get 1 i32.const 1 i32.sub local.tee 1 i32.const 3810 i32.gt_u br_if 0 end
          local.get 1))""", [("long", [3], "ok")] + [("joins", [x], "ok") for x in (0, 1, 2, 5, 8, M32)]


def adv_ir_partitions():
    # Cross the bytecode and block limits independently. Values on the
    # operand stack must survive a cut even in a long straight-line body.
    chain = "i64.const 19 i64.add " * 50000
    diamonds = "local.get 0 if local.get 1 i32.const 1 i32.add local.set 1 end " * 4500
    # The real backedge to pc 0 must bypass one-shot parameter setup.
    # A late local and a call result have different types on either side
    # of the branch. The branch table drops a live stack prefix.
    wat = f"""(module (memory 1)
      (func $next (param f64) (result f64) local.get 0 f64.const 1 f64.add)
      (func (export "linear") (param i64 i64 i32) (result i64 i64)
        local.get 0 local.get 1
        block (param i64) (result i64)
          local.get 2 br_if 0
          {chain}
        end)
      (func (export "diamonds") (param i32) (result i32) (local i32)
        {diamonds} local.get 1)
      (func (export "slots") (param i32 i32 f64) (result i32 f64) (local {"i32 " * 1020} f64)
        loop
          local.get 1023 local.get 2 f64.add call $next local.set 1023
          local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0
        end
        block (result i32)
          i64.const -1
          block (result i32)
            i32.const 17 local.get 1 br_table 0 1 0 1 1
          end
          local.set 4 drop local.get 4 i32.const 1 i32.add
        end
        local.get 1023)
      (func (export "traps") (param i32) (result i32) (local {"i32 " * 480})
        i32.const 4 local.get 0 i32.store
        local.get 0 if local.get 0 i32.load return end i32.const 42))"""
    calls = [("linear", [x, M64, cond], "ok") for x in (0, M64) for cond in (0, 1)]
    calls += [("diamonds", [v], "ok") for v in (0, 1)]
    calls += [("slots", [n, i, bits], "ok") for n in (1, 2, 8) for i in (0, 1, 2, M32)
              for bits in (0x3FE0000000000000, 0x7FF0000000000001, 0x8000000000000000)]
    calls += [("traps", [v], "ok" if v <= 65532 else 4) for v in (0, 4, 65532, 65533, M32)]
    return wat, calls


def adv_passive_data():
    # Empty writes still test both one-past-the-end addresses. Keep a
    # live scalar across the copy, and observe a drop in a separate callee.
    payload = "".join(f"\\{(91 + 17 * i) % 256:02x}" for i in range(97))
    wat = f"""(module (memory 1 2)
      (data $a "{payload}") (data $b (i32.const 64) "abc") (data $e "")
      (func $drop data.drop $a data.drop $a)
      (func (export "copy") (param i32 i32 i32 i32) (result i32)
        local.get 0 local.get 1 i32.add local.get 2 i32.xor
        local.get 3 if call $drop end
        local.get 0 local.get 1 local.get 2 memory.init $a)
      (func (export "grow") (param i32) (result i32)
        i32.const 1 memory.grow
        local.get 0 i32.const 1 i32.const 96 memory.init $a)
      (func (export "other") (param i32)
        i32.const 0 i32.const 0 i32.const 0 memory.init $e
        i32.const 0 i32.const 0 local.get 0 memory.init $b)
      (func (export "two") (param i32)
        i32.const 1 i32.const 0 i32.const 97 memory.init $a
        data.drop $a
        i32.const 10 i32.const 0 local.get 0 memory.init $a))"""
    calls = []
    for d in (0, 19, 65439, 65535, 65536, 65537, M32):
        for a in (0, 1, 96, 97, 98, M32):
            for n in (0, 1, 7, 15, 16, 17, 32, 48, 95, 96, 97, M32):
                for drop in (0, 1):
                    ok = d + n <= 65536 and a + n <= (0 if drop else 97)
                    calls.append(("copy", [d, a, n, drop], "ok" if ok else 4))
    calls += [("grow", [d], "ok" if d + 96 <= 131072 else 4) for d in (0, 65536, 130976, 130977, M32)]
    calls += [(name, [n], "ok" if n == 0 else 4) for name in ("other", "two") for n in (0, 1, M32)]
    return wat, calls


def adv_ir_positions():
    # Exceed 16-bit allocation positions (each block also needs an entry
    # and an exit) while keeping the instruction IDs representable.
    diamonds = " ".join(f"local.get 0 if i32.const {4*k} i32.load drop end" for k in range(2000))
    chain = "i32.clz " * 59000
    # The biased parallel-copy source for the final constant exceeds 65535.
    high = "i32.const 9 i32.rotl i32.const 17 i32.xor " * 16375
    # BC length is independent of the number of surviving SSA values.
    reads = "local.get 0 drop " * 48000
    once = "loop i32.const 0 br_if 0 end"
    return f"""(module (memory 1)
        (func (export "positions") (param i32) (result i32)
          {once} {diamonds} local.get 0 {chain})
        (func (export "high") (param i32) (result i32)
          {once} local.get 0 {high} drop i32.const 4321)
        (func (export "reads") (param i32) (result i32)
          {once} {reads} i32.const 19))""", [
        (name, [arg], "ok") for name in ("positions", "high", "reads") for arg in (0, M32)]


def adv_ir_long_edges():
    # The short bit-test form reaches at most 8191 instructions ahead.
    # Both paths are observable, including an inverted high-bit test.
    chain = "i32.clz " * 10000
    repeated = "i32.const 3 i32.rotl i32.const 5 i32.xor " * 20000
    return f"""(module
        (func (export "far") (param i32) (result i32)
          loop i32.const 0 br_if 0 end
          local.get 0 i32.const 8 i32.and if
            local.get 0 {chain} local.set 0
          end local.get 0)
        (func (export "sign") (param i64) (result i32)
          loop i32.const 0 br_if 0 end
          local.get 0 i64.const 0 i64.lt_s if (result i32)
            local.get 0 i32.wrap_i64 {chain}
          else i32.const 13 end)
        (func (export "repeated") (param i32) (result i32)
          loop i32.const 0 br_if 0 end
          local.get 0 {repeated}))""", [
        (name, [n], "ok") for name in ("far", "repeated") for n in (0, 8, M32)] + [
        ("sign", [n], "ok") for n in (0, 1 << 63, M64)]


def adv_ir_rebuild():
    # More simultaneous invariants than either register bank can hold.
    # Rebuilding an address must preserve i32 wrapping, then apply the
    # memarg displacement without wrapping. Mutable snapshots must survive
    # a later global.set and stay distinct from the new value.
    count = 40
    gs = ['(global $stack (mut i32) (i32.const 128))']
    for k in range(count):
        gs += [f'(global $p{k} i32 (i32.const {k * 16 - 48}))',
               f'(global $f{k} f64 (f64.const {k + 1}.5))']
    init = ' '.join(f'i32.const {k*16+16} i32.const {k*7+3} i32.store' for k in range(count))
    ints = ' '.join(f'global.get $p{k} i32.const 64 i32.add i32.load i32.xor '
                    f'global.get $p{k} i32.add' for k in range(count))
    fps = ' '.join(f'global.get $f{k} f64.mul global.get $f{count-1-k} f64.add' for k in range(count))
    main = f"""(func (export "pressure") (param $n i32) (result i32 f64)
        (local $old i32) (local $acc i32) (local $sum f64)
        {init}
        global.get $stack local.set $old
        local.get $n global.set $stack
        loop $loop
          local.get $acc {ints} local.set $acc
          local.get $sum {fps} local.set $sum
          local.get $n i32.const 1 i32.sub local.tee $n br_if $loop
        end
        local.get $acc local.get $old i32.add global.get $stack i32.xor local.get $sum)
      (func (export "nowrap") (result i32)
        loop i32.const 0 br_if 0 end
        global.get $p0 i32.load offset=64)"""
    return '(module (memory 1) ' + ' '.join(gs) + main + ')', [
        ("pressure", [n], "ok") for n in (1, 2, 3, 4)] + [("nowrap", [], 4)]


def adv_ir_vectors():
    """Map prefixes, scalar tails, cross-lane aliases and packed integer trees."""
    funcs, calls = [], []
    for op in ("add", "sub", "mul", "and", "or", "xor"):
        for dest in (0, 16, 256):
            name = f"map_{op}_{dest}"
            funcs.append(f'''(func (export "{name}") (param i32 i32) (result i32)
              loop
                local.get 0 local.get 0 i32.load local.get 0 i32.load offset=128
                i32.{op} i32.store offset={dest}
                local.get 0 i32.const 4 i32.add local.tee 0 local.get 1 i32.lt_u br_if 0
              end local.get 0)''')
            calls.extend((name, [start, end], None) for start, end in (
                (0, 0), (1, 17), (1, 18), (1, 33), (1, 34), (3, 67), (3, 68),
                (0, 156), (7, 301), (65212, 65280), (65212, 65281), (65533, 1), (M32, 4)))
        for variant in ("straight", "changed", "interrupted"):
            name = f"pack_{op}_{variant}"
            lanes = []
            for lane in range(4):
                delta = 4 * lane
                lane_op = "xor" if variant == "changed" and lane == 2 else op
                if lane == 1 and variant == "interrupted":
                    lanes.append("local.get 2 i32.const 77 i32.store offset=8")
                lanes.append(f"""local.get 2 local.get 2 i32.load offset={delta}
                    local.get 2 i32.load offset={32+delta} i32.{lane_op}
                    local.get 2 i32.load offset={64+delta} i32.add i32.store offset={96+delta}""")
            funcs.append(f'''(func (export "{name}") (param i32 i32) (result i32) (local i32)
              local.get 0 i32.const 255 i32.and local.set 2
              loop {" ".join(lanes)}
                local.get 1 i32.const 1 i32.sub local.tee 1 br_if 0
              end local.get 2 i32.load offset=104)''')
            calls.extend((name, [x, 3], "ok") for x in (0, 3, 16, 255, M32))
    data = "".join(f"\\{(i * 71 + 53) % 256:02x}" for i in range(768))
    return f'(module (memory 1) (data (i32.const 0) "{data}") {" ".join(funcs)})', calls


def adv_prefixes():
    """Guarded whole groups, alias direction, live-outs and ordered reductions."""
    import struct
    funcs, calls = [], []
    pages = []
    for ty, width, fmt in (("f32", 4, "f"), ("f64", 8, "d")):
        # A reassociated fold, or folding products into the running
        # sum before rounding, gives a different answer on these data.
        huge = float(2**(32 if width == 4 else 64))
        eps = 2**(-23 if width == 4 else -52)
        for base, values in ((0, (huge, 1., -huge, 2., 1. + eps, -1., .5, -0.)),
                             (2048, (1., 1., 1., -2., 1. - eps, 1., -.25, -1.))):
            raw = struct.pack("<" + fmt * 128, *(values * 16))
            encoded = "".join(f"\\{b:02x}" for b in raw)
            pages.append(f'(data (i32.const {base + width * 1024}) "{encoded}")')
        a, b = width * 1024, width * 1024 + 2048
        funcs.append(f'''(func (export "fold_{ty}") (param i32 i32 i32 i32 i32 {ty})
          (result {ty} i32 i32 {ty}) (local {ty})
          (loop $more
            (local.set 6 ({ty}.mul ({ty}.load (local.get 0)) ({ty}.load (local.get 1))))
            (local.set 5 ({ty}.add (local.get 5) (local.get 6)))
            ({ty}.store (local.get 2) ({ty}.add (local.get 6) ({ty}.load (local.get 2))))
            ({ty}.store (local.get 3) ({ty}.sub ({ty}.load (local.get 0)) (local.get 6)))
            (local.set 0 (i32.add (local.get 0) (i32.const {width})))
            (local.set 1 (i32.add (local.get 1) (i32.const {width})))
            (local.set 3 (i32.add (local.get 3) (i32.const {width})))
            (br_if $more (local.tee 4 (i32.add (local.get 4) (i32.const -1)))))
          (local.get 5) (local.get 0) (local.get 3) (local.get 6))''')
        for n in (1, 3, 4, 5, 8, 9, 16, 17, 31, 32, 33, 64, 65, 127):
            for cell, dst in ((32, 128), (a, 128), (128, 128), (32, a), (32, a + width),
                              (32, b - width), (32, 65536 - 10 * width), (65535, 128)):
                calls.append((f"fold_{ty}", [a, b, cell, dst, n, 1], None))
        for stride in (1, 2):
            name = f"pair_{ty}_{stride}"
            lanes = []
            for lane in reversed(range(stride)):
                d = width * lane
                lanes.append(f'''({ty}.store offset={d} (local.get 0)
                  ({ty}.add ({ty}.mul ({ty}.load offset={d} (local.get 1)) (local.get 3))
                            ({ty}.load offset={d} (local.get 0))))''')
            funcs.append(f'''(func (export "{name}") (param i32 i32 i32 {ty}) (result i32 {ty})
              (loop $more {" ".join(lanes)}
                (local.set 1 (i32.add (local.get 1) (i32.const {stride * width})))
                (br_if $more (i32.ne (local.get 2)
                  (local.tee 0 (i32.add (local.get 0) (i32.const {stride * width}))))))
              (local.get 0) (local.get 3))''')
            for n in (1, 4, 7, 8, 9, 31, 32, 33, 61):
                for dst in (64, a, a + width, b, 65488, M32 - 3):
                    for bits in ([0x3f800001, 0x80000000, 0x7f800081] if width == 4 else
                                 [0x3ff0000000000001, 1 << 63, 0x7ff0000000000081]):
                        calls.append((name, [dst, a, (dst + n * stride * width) & M32, bits], None))
    # Include partial byte overlaps and a trapping extra load after a
    # store. Only the interpreter's prefix of the writes may be visible.
    for ty, load, store, width in (("i32", "load8_u", "store8", 1), ("i32", "load16_u", "store16", 2),
                                   ("i32", "load", "store", 4), ("i64", "load", "store", 8)):
        name = f"stream_{width}"
        funcs.append(f'''(func (export "{name}") (param i32 i32 i32 i32) (result i32 i32)
          (loop $more
            ({ty}.{store} offset=13 (local.get 0) ({ty}.{load} offset=7 (local.get 1)))
            (drop ({ty}.{load} (local.get 2)))
            (local.set 0 (i32.add (local.get 0) (i32.const {width})))
            (local.set 1 (i32.add (local.get 1) (i32.const {width})))
            (local.set 2 (i32.add (local.get 2) (i32.const {width})))
            (br_if $more (local.tee 3 (i32.sub (local.get 3) (i32.const 1)))))
          (local.get 0) (local.get 1))''')
        for n in (1, 9, 17, 33, 64, 65, 129):
            for dst in (1, 4084, 4085, 4096, 65421, M32 - 8):
                for guard in (1024, 65532, 65502):
                    calls.append((name, [dst, 4089, guard, n], None))
    # A broadcast from inside the destination can be stable, change
    # part way through, or straddle two *different* output elements.
    for cmp in ("lt_s", "lt_u", "gt_s", "gt_u", "le_s", "ge_u"):
        for reverse in (False, True):
            name = f"pick_{cmp}_{int(reverse)}"
            x, y = (6, 5) if reverse else (5, 6)
            funcs.append(f'''(func (export "{name}") (param i32 i32 i32 i32 i32)
              (result i32 i32 i32) (local i32 i32)
              (loop $more
                (local.set 5 (i32.load (local.get 0)))
                (local.set 6 (i32.add (i32.load (local.get 2))
                  (i32.xor (i32.load (local.get 1)) (local.get 4))))
                (i32.store (local.get 0)
                   (select (local.get {x}) (local.get {y})
                           (i32.{cmp} (local.get 5) (local.get 6))))
                (local.set 0 (i32.add (local.get 0) (i32.const 4)))
                (local.set 1 (i32.add (local.get 1) (i32.const 4)))
                (br_if $more (local.tee 3 (i32.sub (local.get 3) (i32.const 1)))))
              (i32.load (local.get 2)) (local.get 5) (local.get 6))''')
            for offset in (-32, -4, -3, -1, 0, 1, 4, 9, 36, 64, 124, 127, 128, 132):
                for mask in (0, 1, M32, 0x7fffffff):
                    calls.append((name, [4096, 6144, 4096 + offset, 33, mask], None))
            for a, b, cell in ((65504, 4096, 65508), (4096, 65501, 4100),
                               (4096, 4093, 4112), (4096, 4096, 4104),
                               (4097, 6145, 4105), (4096, 6144, 65533)):
                calls.append((name, [a, b, cell, 37, M32], None))
    return f'(module (memory 1) {" ".join(pages)} {" ".join(funcs)})', calls


def adv_bundles():
    """Straight-line lane DAGs, overlap in both directions and observable late traps."""
    import struct
    pages, funcs, calls = [], [], []
    for ty, w, bits in [
        ("i32", 4, [0, 7, 0x80000000, 0x7fffffff, M32, 3, 5, 11]),
        ("f32", 4, [0, 0x80000000, 0x7fc12345, 0x7f800001, 0x3f800001, 0xbf800000, 2, 0x3f7ffffe]),
        ("f64", 8, [0, 1 << 63, 0x7ff8123456789000, 0x7ff0000000000001,
                    0x3ff0000000000001, 0xbff0000000000000, 2, 0x3feffffffffffffe]),
    ]:
        lanes = 16 // w
        a = 4096 * len(pages) + 512
        b = a + 2048
        for p, vs in ((a, bits), (b, bits[4:] + bits[:4])):
            data = struct.pack("<" + ("I" if w == 4 else "Q") * 32, *(vs * 4))
            encoded = "".join(f"\\{x:02x}" for x in data)
            pages.append(f'(data (i32.const {p}) "{encoded}")')
        for mode in ("static", "dynamic", "copy", "live", "different", "branch", "wrap"):
            name = f"bundle_{ty}_{mode}"
            seq = []
            for lane in range(lanes):
                off = lane * w
                def ptr(n):
                    if mode == "static":
                        return f"(i32.const {(256, a, b)[n]})"
                    if mode == "wrap":
                        return f"(i32.add (local.get {n}) (i32.const {off}))"
                    return f"(local.get {n})"
                d = off if mode != "wrap" else 0
                x = f"({ty}.load offset={d} {ptr(1)})"
                y = f"({ty}.load offset={d} {ptr(2)})"
                op = "sub" if mode == "different" and lane == lanes - 1 else "add"
                expr = f"({ty}.{op} ({ty}.mul {x} (local.get 3)) {y})"
                if mode == "copy":
                    expr = x
                elif mode == "live" and lane == 0:
                    expr = f"(local.tee 4 {expr})"
                seq.append(f"({ty}.store offset={d} {ptr(0)} {expr})")
            body = " ".join(seq)
            if mode == "branch":
                body = f"(if (result i32) (i32.and (local.get 0) (i32.const 1)) (then {body} (i32.const 1)) (else (i32.const 2)))"
            else:
                body += " (local.get 1)"
            funcs.append(f'''(func (export "{name}") (param i32 i32 i32 {ty})
              (result i32 {ty}) (local {ty}) {body} (local.get 4))''')
            for dst, x, y in [(64, a, b), (65, a + 1, b + 2), (a, a, b), (b, a, b), (a - 1, a, b),
                              (a + 1, a, b), (a + w, a, b), (b + w, a, b), (a + 15, a, b),
                              (65520, a, b), (65521, a, b), (65535, a, b), (67, 65521, b),
                              (68, a, 65535 - w), (M32 - 3, a, b), (a, M32 - 2, b)]:
                for scalar in bits[1:5]:
                    calls.append((name, [dst, x, y, scalar], None))
    return f'(module (memory 1) {" ".join(pages)} {" ".join(funcs)})', calls


def adv_short_prefix():
    """Constant loop bounds, including a partial last vector and an internal exit."""
    funcs, calls = [], []
    for ty, w in (("i32", 4), ("f32", 4), ("f64", 8)):
        for n in (0, 1, 2, 3, 4, 5, 7, 8, 9, 11, 12, 13, 16, 19, 31, 35):
            name = f"short_{ty}_{n}"
            def lane(offset):
                return f"""({ty}.store offset={offset} (local.get 4)
                  ({ty}.add ({ty}.load offset={offset} (local.get 5)) ({ty}.load (local.get 2))))"""
            funcs.append(f"""(func (export "{name}") (param i32 i32 i32) (result i32 i32)
              (local i32 i32 i32)
              (block $done
                (loop $next
                  (local.set 4 (i32.add (local.get 0) (local.get 3)))
                  (local.set 5 (i32.add (local.get 1) (local.get 3)))
                  {lane(0)}
                  (br_if $done (i32.eq (local.get 3) (i32.const {2*w*n})))
                  {lane(w)}
                  (local.set 3 (i32.add (local.get 3) (i32.const {2*w})))
                  (br $next)))
              (local.get 4) (local.get 5))""")
            for a, b, c in ((256, 2048, 64), (2051, 2048, 64), (512, 2048, 513),
                            (256, 2048, 2072), (65536 - (2*n+1)*w, 2048, 64),
                            (65536 - (2*n+1)*w + 1, 2048, 64), (256, 65408, 64), (M32 - 4, 256, 64)):
                calls.append((name, [a, b, c], None))
    raw = "".join(f"\\{((i * 59 + 135) & 255):02x}" for i in range(640))
    return f'(module (memory 1) (data (i32.const 2048) "{raw}") (data (i32.const 64) "{raw}") {" ".join(funcs)})', calls


def adv_strip_exit():
    """Exit after the first unrolled component and before the next update."""
    funcs, calls = [], []
    for width, ty in ((4, "i32"), (4, "f32"), (8, "f64")):
        step = width * 2
        for down in (False, True):
            op = "sub" if down else "add"
            bound = 0 if down else 256
            name = "partial_" + ty + "_" + op
            def expr(d):
                return f"({ty}.add ({ty}.load offset={d} (local.get 4)) ({ty}.mul ({ty}.load (local.get 3)) ({ty}.load offset={d} (local.get 5))))"
            funcs.append(f'''(func (export "{name}") (param i32 i32 i32 i32) (result i32 i32 {ty})
              (local i32 i32 {ty})
              (block $done
                (loop $more
                  (local.set 4 (i32.add (local.get 0) (local.get 1)))
                  (local.set 5 (i32.add (local.get 0) (local.get 2)))
                  ({ty}.store (local.get 4) {expr(0)})
                  (br_if $done (i32.eq (local.get 0) (i32.const {bound})))
                  ({ty}.store offset={width} (local.get 4) (local.tee 6 {expr(width)}))
                  (local.set 0 (i32.{op} (local.get 0) (i32.const {step})))
                  (br $more)))
              (local.get 0) (local.get 5) (local.get 6))''')
            for n in (0, 1, 2, 3, 4, 7, 8, 9, 11, 13, 16):
                start = bound + (step * n if down else -step * n)
                for dest, source, cell in [(4096, 2048, 2048), (4096, 4096, 3072),
                                           (2048 + width, 2048, 2056), (2048, 4096, 2065),
                                           (65536 - 256, 2048, 4096), (1024, 65264, 65533),
                                           (1024, 65276, 2048), (M32 - 6, 1024, 4096)]:
                    calls.append((name, [start, dest, source, cell], None))
    data = "".join(f"\\{((i * 23 + 113) & 255):02x}" for i in range(512))
    return f'(module (memory 1) (data (i32.const 2048) "{data}") (data (i32.const 4096) "{data}") {" ".join(funcs)})', calls


def adv_index_limits():
    """Scaled memory indices must wrap as i32 before adding the memarg."""
    funcs, calls = [], []
    cases = ((0, 1, 32, "ne"), (3, 5, 63, "ne"), (1, 2, 30, "ne"),
             (7, 1, 37, "lt_u"), (1, 3, 64, "le_u"), (0, 1, 10, "ge_u"),
             (0x20000000, 1, 0x20000017, "ne"), (0x40000003, 1, 27, "ne"),
             (0, 0x40000001, 5, "ne"), (0, 0x20000001, 256, "lt_u"),
             (0x40000001, 1, 50, "lt_s"), (4, 0xffffffff, 0, "ne"),
             (10, 3, 10, "ne"), (0x80000002, 2, 0x80000010, "le_u"))
    for j, (start, step, end, cmp) in enumerate(cases):
        for shift in (2, 3):
            for dynamic in (False, True):
                name = f"index_{j}_{shift}_{int(dynamic)}"
                start_expr = "(i32.and (local.get 0) (i32.const 7))" if dynamic else f"(i32.const {start})"
                addr = f"(i32.shl (local.get 2) (i32.const {shift}))"
                load = f"(i32.load offset=19 {addr})" if shift == 2 else f"(i32.wrap_i64 (i64.load offset=23 {addr}))"
                store = f"(i32.store offset=99 {addr} (local.get 3))" if shift == 2 else \
                        f"(i64.store offset=103 {addr} (i64.extend_i32_u (local.get 3)))"
                funcs.append(f"""(func (export "{name}") (param i32 i32) (result i32 i32)
                  (local i32 i32)
                  (local.set 2 {start_expr})
                  (block $stop (loop $loop
                    (local.set 3 (i32.add (local.get 3) {load}))
                    (br_if $stop (i32.eqz (local.tee 1 (i32.sub (local.get 1) (i32.const 1)))))
                    (local.set 2 (i32.add (local.get 2) (i32.const {step})))
                    {store}
                    (br_if $loop (i32.{cmp} (local.get 2) (i32.const {end})))))
                  (local.get 3) (local.get 2))""")
                calls += [(name, [x, n], None) for x in (0, 1, 6, 11) for n in (1, 2, 7, 59)]
    raw = "".join(f"\\{((i * 53 + 59) & 255):02x}" for i in range(2048))
    return f'(module (memory 1) (data (i32.const 0) "{raw}") {" ".join(funcs)})', calls


def adv_vector_exit():
    """An exact vector trip can bypass the suffix only with complete live-outs."""
    funcs, calls = [], []
    for lanes, step in ((1, 1), (2, -3), (3, 27), (4, -64), (6, 7), (8, 0x7fffffff)):
        name = f"exit_{lanes}"
        body = []
        for lane in range(lanes):
            term = f"(f64.mul (f64.load offset={8*lane} (local.get 0)) (f64.load offset={8*lane} (local.get 1)))"
            body.append(f"(local.set 5 (f64.add (local.get 5) {term}))")
            if lanes != 1:
                body.append("(f64.store (local.get 2) (local.get 5))")
        funcs.append(f'''(func (export "{name}") (param i32 i32 i32 i32 i32 f64)
            (result i32 i32 i32 f64 i32 i32 i32)
            (local i32 i32 i32)
            (loop $again
              (local.set 6 (i32.add (local.get 0) (i32.const -17)))
              (local.set 7 (i32.shl (local.get 3) (i32.const 2)))
              (local.set 8 (i32.sub (local.get 4) (local.get 1)))
              {" ".join(body)}
              (local.set 0 (i32.add (local.get 0) (i32.const {lanes*8})))
              (local.set 1 (i32.add (local.get 1) (i32.const {lanes*8})))
              (local.set 3 (i32.add (local.get 3) (i32.const {step})))
              (br_if $again (i32.ne (local.get 3) (local.get 4))))
            (local.get 0) (local.get 1) (local.get 3) (local.get 5)
            (local.get 6) (local.get 7) (local.get 8))''')
        for trips in (1, 2, 3, 4, 6, 7, 8, 9, 15, 16, 17, 24, 31):
            for start in (0, M32 - 3, 0x80000001, 98):
                bound = (start + step * trips) & M32
                for a, b, dst in ((2048, 4096, 96), (2049, 4100, 64), (2048, 4096, 2055),
                                  (65536 - 8*lanes*trips, 4096, 96), (2048, 65446, 128)):
                    calls.append((name, [a, b, dst, start, bound, 0], None))
            # Equal endpoints on entry and unreachable bounds must not
            # suppress the first iteration, partial stores or late fault.
            for end in (0, 5):
                calls.append((name, [65536 - 8*lanes*trips, 4096, 96, 0, end, 1], None))
    raw = "".join(f"\\{((i * 71 + 31) & 255):02x}" for i in range(4096))
    return f'(module (memory 1) (data (i32.const 2048) "{raw}") {" ".join(funcs)})', calls


def adv_dot_stores():
    """Closed dot products and partial stores visible on alias and trap exits."""
    import struct
    funcs, calls = [], []
    for n, step in ((6, 8), (7, 32), (12, 56), (16, 320), (22, 2040)):
        for mode in ("add", "sub", "reverse", "live", "alias"):
            name = f"chain_{mode}_{n}"
            lanes = []
            for k in range(n):
                x = f"(f64.load offset={8*k} (local.get 0))"
                y = f"(f64.load (i32.add (local.get 1) (i32.const {step*k})))"
                term = f"(f64.mul {x} {y})"
                if mode == "reverse":
                    value = f"(f64.sub {term} (local.get 3))"
                elif mode == "sub":
                    value = f"(f64.sub (local.get 3) {term})"
                else:
                    value = f"(f64.add (local.get 3) {term})"
                lanes.append(f"(f64.store (local.get 2) (local.tee 3 {value}))")
                if k == 2 and mode == "live":
                    lanes.append("(local.set 4 (local.get 3))")
                if k == 2 and mode == "alias":
                    lanes.append("(i32.store (local.get 1) (i32.const 97))")
            funcs.append(f'''(func (export "{name}") (param i32 i32 i32 f64)
              (result f64) (local f64) {" ".join(lanes)} (local.get 4))''')
            for init in (0, 1, 0x8000000000000000, 0x7ff0123412345678, 0x3ff0000000000000):
                for a, b, dst in ((1024, 4096, 256), (1025, 4101, 257), (1024, 1024, 65528),
                                  (1024, 4096, 1033), (1024, 4096, 4096 + step * 2),
                                  (1024, 4096, 4096 + step * (n - 1) - 7),
                                  (1024, 4096, 4096 - 7), (1024, 4096, 4096 + step * (n - 1) + 7),
                                  (1024, 4096, 65529), (65536 - (8*n) + 1, 4096, 256),
                                  (1024, 65536 - (n-1)*step - 8, 256),
                                  (1024, 65536 - (n-1)*step - 7, 256),
                                  (1024, M32 - step, 256), (M32, 4096, 256)):
                    calls.append((name, [a, b, dst, init], None))
    eps = 2.**-52
    raw = struct.pack("<8d", 2.**60, 1., -2.**60, 4., 1. + eps, 1. - eps, -2., 0.5)
    pattern = "".join(f"\\{b:02x}" for b in raw * 80)
    return f'(module (memory 1) (data (i32.const 1024) "{pattern}") {" ".join(funcs)})', calls


def adv_affine():
    """Strided inputs, partial sums in memory, odd unrolls and late faults."""
    import struct
    funcs, calls = [], []
    # Cancellation and products close to a rounding boundary distinguish
    # an ordered chain from horizontal reassociation or contraction.
    eps, huge = 2.0**-52, 2.0**64
    values = (huge, 1., -huge, 1. + eps, 1. - eps, -1., -0., 0.25)
    raw = struct.pack("<8d", *values) * 128
    data = "".join(f"\\{b:02x}" for b in raw)
    for lanes, pitch, step in ((2, 24, 1), (3, 40, 3), (4, 8, 32), (5, 16, 15), (6, 8, 48), (8, 64, 512)):
        for mode in ("sum", "sub", "reverse", "update", "copy", "cross"):
            name = f"affine_{mode}_{lanes}"
            body = []
            for lane in range(lanes):
                # Exercise both i32 pointer arithmetic and memarg offsets.
                dst = f"(i32.add (local.get 2) (i32.const {8 * lane}))"
                a = f"(f64.load offset={8 * lane} (local.get 0))"
                b = f"(f64.load (i32.add (local.get 1) (i32.const {pitch * lane})))"
                term = f"(f64.mul {a} {b})"
                if mode == "copy":
                    body.append(f"(f64.store {dst} {b})")
                elif mode == "update":
                    body.append(f"(f64.store {dst} (f64.add (f64.load {dst}) {term}))")
                else:
                    if mode == "reverse":
                        value = f"(f64.sub {term} (local.get 4))"
                    elif mode == "cross" and lane == 1:
                        value = f"(f64.add (local.get 4) (f64.mul {term} (local.get 4)))"
                    else:
                        op = "sub" if mode == "sub" else "add"
                        value = f"(f64.{op} (local.get 4) {term})"
                    body.append(f"(local.set 4 {value})")
                    if mode != "sum":
                        body.append("(f64.store (local.get 2) (local.get 4))")
            if mode in ("copy", "update"):
                body.append(f"(local.set 2 (i32.add (local.get 2) (i32.const {8 * lanes})))")
            funcs.append(f'''(func (export "{name}") (param i32 i32 i32 i32 f64)
              (result i32 i32 i32 f64)
              (loop $again
                {" ".join(body)}
                (local.set 0 (i32.add (local.get 0) (i32.const {8 * lanes})))
                (local.set 1 (i32.add (local.get 1) (i32.const {pitch * lanes})))
                (br_if $again (local.tee 3 (i32.sub (local.get 3) (i32.const {step})))))
              (local.get 0) (local.get 1) (local.get 2) (local.get 4))''')
            for trips in (1, 2, 3, 4, 5, 8, 11, 17):
                for a, b, dst, init in (
                    (2048, 6144, 16384, 0), (2048, 6144, 16384, 0x7ff0000000000001),
                    (2051, 6143, 16385, 0x8000000000000000),
                    (2048, 6144, 2048, 1), (2048, 6144, 2061, 1),
                    (2048, 6144, 6144 + pitch, 1), (65512, 6144, 128, 1),
                    (2048, 65536 - pitch * 7, 128, 1), (2048, 6144, 65500, 1),
                    (2048, M32 - 3, 512, 1), (M32 - 4, 6144, 512, 1),
                ):
                    calls.append((name, [a, b, dst, trips * step, init], None))
    return f'(module (memory 1) (data (i32.const 2048) "{data}") {" ".join(funcs)})', calls


def adv_ir_groups():
    """Whole unroll groups, nondivisible trips, wrap, and traps on any copy."""
    funcs, calls = [], []
    for i, (start, delta, end, cmp) in enumerate([
        (0, 1, 16, "lt_u"), (1, 1, 17, "ne"), (0, 4, 32, "lt_u"),
        (64, -4, 16, "gt_u"), (8, -1, 0, ""), (9, -1, 0, ""),
        (1, 1, 8, "ne"), (1, 2, 16, "lt_u"), (0, 3, 12, "ne"),
        (-4, 1, 4, "ne"), (-17, 2, -1, "lt_u"), (1, -1, -3, "ne"),
        (1, 1, 0, "lt_u"), (0, 1, 1, "ne"), (2, 1, 4, "lt_u"),
    ]):
        name = f"group_{i}"
        test = f"i32.const {end} i32.{cmp}" if cmp else ""
        funcs.append(f"""(func (export "{name}") (param i32) (result i32) (local i32 i32)
          i32.const {start} local.set 1
          loop
            local.get 0 local.get 2 i32.const 33 i32.mul local.get 1 i32.xor local.tee 2 i32.store
            local.get 0 i32.const 4 i32.add local.set 0
            local.get 1 i32.const {delta} i32.add local.tee 1 {test} br_if 0
          end local.get 2 local.get 1 i32.xor)""")
        for addr in (0, 1, 65520, 65524, 65528, 65532, 65533):
            calls.append((name, [addr], None))
    return "(module (memory 1)" + "".join(funcs) + ")", calls


def adv_ir_nan_bits():
    """Check canonical magnitude after invalid arithmetic and exact bits through sign operations."""
    funcs, calls = [], []
    for bits, quiet, payload in ((32, 0x7fc00000, 0x7fa12345), (64, 0x7ff8000000000000, 0x7ff0123412341234)):
        t, it = f"f{bits}", f"i{bits}"
        sign = 1 << (bits - 1)
        # No noncanonical input. An invalid result may differ only in sign.
        funcs.append(f"""(func (export "canonical{bits}") (param {it}) (result {it})
          local.get 0 {t}.reinterpret_{it} {t}.const 0 {t}.div
          {it}.reinterpret_{t} {it}.const {sign-1} {it}.and)""")
        for x in (0, sign, quiet, quiet | sign):
            calls.append((f"canonical{bits}", [x], "ok"))
        # Reinterpretation and sign manipulation must preserve all payload
        # bits, even of a signaling input. Observe each intermediate store.
        funcs.append(f"""(func (export "preserve{bits}") (param {it} i32) (result {it}) (local {t})
          i32.const 0 local.get 0 {t}.reinterpret_{it} {t}.store
          loop
            i32.const 0 {t}.load local.set 2
            i32.const 8 local.get 2 {t}.abs {t}.store
            i32.const 16 local.get 2 {t}.neg {t}.store
            i32.const 24 local.get 2 {t}.const -1 {t}.copysign {t}.store
            i32.const 32 local.get 2 local.get 2 {t}.neg local.get 1 i32.const 1 i32.and select {t}.store
            local.get 1 i32.const 1 i32.sub local.tee 1 br_if 0
          end i32.const 32 {t}.load {it}.reinterpret_{t})""")
        for x in (0, sign, quiet, quiet | sign, payload, payload | sign, quiet + 1):
            calls.append((f"preserve{bits}", [x, 3], "ok"))
    return "(module (memory 1)" + "".join(funcs) + ")", calls


def adv_fp_paths():
    """Only arithmetic may quiet and normalize a NaN, including across merges."""
    funcs, calls = [], []
    for bits, quiet, payload in ((32, 0x7fc00000, 0x7fa12345), (64, 0x7ff8000000000000, 0x7ff0123412341234)):
        t, it = f"f{bits}", f"i{bits}"
        sign = 1 << (bits - 1)
        funcs.append(f"""(func $step{bits} (param {t}) (result {t})
          local.get 0 {t}.const 0 {t}.add)""")
        for src in ("raw", "signed", "call", "zero", "literal", "computed"):
            initial = {"raw": "(local.get 3)", "signed": f"({t}.neg (local.get 3))",
                       "call": f"(call $step{bits} (local.get 3))", "zero": f"({t}.const -0)",
                       "literal": f"({t}.const -nan:0x1337)",
                       "computed": f"({t}.mul (local.get 3) ({t}.const -2))"}[src]
            name = f"paths_{bits}_{src}"
            funcs.append(f"""(func (export "{name}") (param {it} i32 i32) (result {it})
              (local {t} {t})
              (local.set 3 ({t}.reinterpret_{it} (local.get 0)))
              (local.set 4 {initial})
              (block $exit
                (br_if $exit (i32.eqz (local.get 1)))
                (loop $loop
                  (local.set 4 ({t}.add (local.get 4) (local.get 3)))
                  (br_if $loop (local.tee 1 (i32.sub (local.get 1) (i32.const 1))))))
              ({t}.store (i32.const 8) (local.get 4))
              ({t}.store (i32.const 16)
                (select (local.get 4) ({t}.sub (local.get 3) (local.get 3)) (local.get 2)))
              ({t}.store (i32.const 24) ({t}.neg (local.get 4)))
              ({it}.reinterpret_{t} ({t}.load (i32.const 16))))""")
            for x in (0, sign, 1, sign + 1, quiet, quiet | sign, payload, payload | sign, quiet + 1):
                for n in (0, 1, 9):
                    for flag in (0, 1):
                        calls.append((name, [x, n, flag], None))
    return "(module (memory 1)" + "".join(funcs) + ")", calls


def adv_ir_frame_pressure():
    """Exercise mixed scalar/vector spills and crossed calls at the operand-stack limit."""
    # Fetch distinct words before a store invalidates load-forwarding.
    # The tall frame forces the same region backend as oversized functions.
    words = " ".join(f"local.get 0 i32.load offset={4*k}" for k in range(254))
    wide = " ".join(f"local.get 0 v128.load offset={16*k}" for k in range(126))
    blob = "".join(f"\\{(11*k + 13) & 255:02x}" for k in range(2048))
    wat = f"""(module (memory 1) (data (i32.const 0) "{blob}")
      (func $overwrite i32.const 16 i64.const 0 i64.store i32.const 704 i32.const -1 i32.store)
      (func (export "scalars") (param i32) (result i32) (local {"i32 "*480})
        {words} i32.const 20 v128.load i8x16.extract_lane_u 2 call $overwrite
        {"i32.add "*254})
      (func (export "vectors") (param i32) (result i32) (local {"i32 "*480})
        {wide} call $overwrite
        {"i32x4.add "*125} i32x4.extract_lane 3)
      (func (export "select") (param i32 i32) (result i64) (local {"i64 "*481})
        local.get 0 if (result v128)
          local.get 1 v128.load f64x2.sqrt
        else
          local.get 1 v128.load f32x4.sqrt
        end
        i64x2.extract_lane 1))"""
    calls = [(tag, [n], None) for tag in ("scalars", "vectors") for n in (0, 1, 9, 255, 65525, M32)]
    calls += [("select", [k, n], None) for k in (0, 1) for n in (0, 55, 125, 65520, 65521)]
    return wat, calls


def adv_ir_regions():
    """Shuffled call arguments, repeated reloads, shared latches and NaN sinks."""
    n = 30
    init = " ".join(f"local.get 1 i32.load offset={4*k} local.set {k+2}" for k in range(n))
    mix = " ".join(f"local.get {k+2} i32.add i32.const 7 i32.rotl local.get {k+2} i32.xor"
                   for k in reversed(range(n)))
    wat = f'''(module (memory 1) (data (i32.const 1) "bit-patterns-for-live-through-values")
      (type $t (func (param i32) (result i32)))
      (table 2 funcref) (elem (i32.const 0) $a $b)
      (func $a (type $t) local.get 0 i32.const 5 i32.add)
      (func $b (type $t) local.get 0 i32.const 31 i32.mul)
      (func (export "ranges") (param i32 i32) (result i32) (local {"i32 " * n})
        {init}
        loop
          local.get 1 local.get 0 i32.const 1 i32.and call_indirect (type $t)
          {mix} local.set 1
          local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0
        end local.get 1)
      (func (export "latch") (param i32 i32) (result i32)
        loop local.get 0 i32.const 1 i32.and
          if local.get 1 i32.const 7 i32.add local.set 1
          else local.get 1 i32.const 3 i32.mul local.set 1 end
          local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0
        end local.get 1)
      (func (export "observe") (param i32 i32) (result i32) (local f32)
        local.get 1 f32.reinterpret_i32 local.set 2
        loop local.get 2 local.get 2 f32.mul local.set 2
          local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0 end
        local.get 2 f32.neg i32.reinterpret_f32))'''
    return wat, [(name, [n, x], "ok") for name in ("ranges", "latch", "observe")
                 for n in (1, 2, 9) for x in ((0, 1, 8) if name == "ranges"
                                             else (0, 0x80000000, 0x7fa12345, M32))]


def adv_guarded_recursion():
    """Early identity returns still consume depth and value-stack budget."""
    funcs, calls = [], []
    for name, count, cmp, arms in (
        ("short", 0, "lt_u", True), ("inverted", 0, "ge_u", False), ("deep", 20, "lt_u", True)
    ):
        locals_ = "(local " + "i32 " * count + ")" if count else ""
        call = (f"local.get 0 local.get 1 i32.const 1 i32.sub call ${name} "
                "i32.const 3 i32.add")
        yes, no = ("local.get 0", call) if arms else (call, "local.get 0")
        funcs.append(f"""(func ${name} (export "{name}") (param i32 i32) (result i32) {locals_}
            local.get 1 i32.const 1 i32.{cmp}
            if (result i32) {yes} else {no} end)""")
        for n in (0, 1, 2, 5, *value_edges(744), *DEPTHS):
            calls.append((name, [M32 - 3, n], None))
    # A side effect on the apparently trivial edge must not be skipped.
    funcs.append("""(func $observed (export "observed") (param i32) (result i32)
        local.get 0 i32.const 7 i32.le_u if (result i32)
          i32.const 0 local.get 0 i32.store local.get 0
        else local.get 0 i32.const 1 i32.sub call $observed i32.const 1 i32.add end)""")
    calls.extend(("observed", [n], None) for n in (5, 12, 1028))
    return "(module (memory 1) " + " ".join(funcs) + ")", calls


def adv_shadow_frame():
    """Per-field SSA joins, partial alias kills, escape and trap visibility."""
    funcs, calls = [], []
    for ty, size in (("i32", 4), ("i64", 8)):
        for name, before, after in (
            ("slot", "", ""),
            ("partial", "local.get 3 i32.const 213 i32.store8", ""),
            ("escaping", "local.get 4 call $escape", ""),
            ("fault", "", "local.get 3 i32.const 17 i32.store"),
            ("safe", "local.get 4 i32.const 7 i32.store offset=24", ""),
            ("twice", "", f"local.get 4 local.get 1 {ty}.store offset=5"),
        ):
            label = name + ty
            funcs.append(f'''(func (export "{label}") (param i32 {ty} i32 i32) (result {ty}) (local i32)
              global.get 0 i32.const 32 i32.sub local.tee 4 global.set 0
              local.get 0 if
                local.get 4 local.get 1 {ty}.store offset=5
              else
                local.get 4 local.get 1 {ty}.const 123 {ty}.xor {ty}.store offset=5
              end
              loop
                {before}
                local.get 4 local.get 4 {ty}.load offset=5 {ty}.const 3 {ty}.mul
                local.get 1 {ty}.add {ty}.store offset=5
                {after}
                local.get 2 i32.const 1 i32.sub local.tee 2 br_if 0
              end
              local.get 4 {ty}.load offset=5
              local.get 4 i32.const 32 i32.add global.set 0)''')
            for flag in (0, 1):
                for alias in (64, 1028, 1029, 1029+size-1, 1029+size, 65534, M32):
                    calls.append((label, [flag, 0x87654321, 1 + flag * 16, alias], None))
    return ('''(module (memory 1) (global (mut i32) (i32.const 1056))
             (func $escape (param i32) i32.const 0 local.get 0 i32.store
               local.get 0 i32.const 19 i32.store8 offset=7) ''' + " ".join(funcs) + ")"), calls


def adv_invariant_ranges():
    """Boundary bytes, skipped entries, scaled wrap and the original fault order."""
    funcs, calls = [], []
    for cmp, step in (("lt_u", 1), ("lt_u", 4), ("ne", 4)):
        for scale in (0, 2):
            name = f"range_{cmp}_{step}_{scale}"
            target = "local.get 0" if not scale else "local.get 3 local.get 0 i32.const 2 i32.shl i32.add"
            funcs.append(f'''(func (export "{name}") (param i32 i32 i32 i32)
                (local $sum i32)
                local.get 1 if
                loop
                  {target}
                  local.get 2 i32.load offset=3
                  local.get 2 i32.load16_u offset=10 i32.xor
                  local.get $sum i32.add i32.const 1 i32.add local.tee $sum
                  i32.store offset=5
                  local.get 0 i32.const {step} i32.add local.tee 0
                  local.get 1 i32.{cmp} br_if 0
                end end)''')
            for first, end, base in ((16, 80, 8), (16, 20, 8), (16, 0, 8),
                                     (65528, 65532, 0), (16, 80, M32-67),
                                     (M32-3, M32, 16), (0x40000001, 0x40000011, 0)):
                if cmp == "ne" and ((first-end) & (step-1)):
                    continue
                lo = (base + (first << scale)) & M32 if scale else first
                hi = (lo + ((end-first-step) << scale)) & M32
                for p in (0, 512, lo-7, lo-6, lo-2, lo+2, hi+5, hi+6, 65525, M32):
                    calls.append((name, [first, end, p & M32, base], None))
    funcs.append('''(func (export "fixed") (param i32 i32 i32)
        loop local.get 0 local.get 1 i64.load offset=5
          i64.const 7 i64.add i64.store offset=3
          local.get 2 i32.const 1 i32.sub local.tee 2 br_if 0 end)''')
    calls += [("fixed", [40, p, 7], None) for p in (0, 30, 31, 38, 45, 46, 65523, 65524, M32)]
    return "(module (memory 1) " + " ".join(funcs) + ")", calls


def adv_dynamic_abi():
    """Mutable dispatch with late FP arguments, mixed results and register cycles."""
    types = (["i64"] * 36 + ["f64", "f32"] * 5 + ["i32"] * 8)
    params = " ".join(types)
    args = " ".join(f"local.get {k}" for k in range(len(types)))
    locals_ = "(local " + "i32 " * 68 + ")"
    wat = f"""(module
      (type $t (func (param {params}) (result f64 i64 f32 i32 f64 i64 f32 i32)))
      (table 2 funcref) (elem (i32.const 0) $a $b)
      (func $a (type $t) {locals_}
        local.get 36 local.get 4 local.get 37 local.get 46
        local.get 44 local.get 33 local.get 43 local.get 53)
      (func $b (type $t) {locals_}
        local.get 42 local.get 5 local.get 45 local.get 47
        local.get 38 local.get 34 local.get 39 local.get 52)
      (func (export "slot") (param i32) (result i32)
        local.get 0 ref.null func table.set 0
        local.get 0 table.get 0 ref.is_null)
      (func (export "peek") (param i32) (result i32)
        local.get 0 table.get 0 ref.is_null)
      (func (export "swap") (type $t)
        i32.const 0 ref.func $b table.set 0
        {args} i32.const 0 call_indirect (type $t)))"""
    edges = [(name, [i], 0 if i < 2 else 11) for name in ("peek", "slot")
             for i in (0, 1, 2, 65535, M32)]
    return wat, edges + [("swap", [((i+seed) * 0x94d049bb133111eb) % (1 << int(t[1:]))
                           for i, t in enumerate(types)], "ok") for seed in range(9)]


def adv_stack_abi():
    """Forward calls, cycles, live values in both banks and cold mixed returns."""
    # Keep the child and grandchild as distinct native activations.
    locals_ = "(local " + "i32 " * 65 + ")"
    # The high-water mark forces checked interpreter entry near the
    # value limit even when this arm is skipped and the call can return.
    deep = "i64.const 23 " * 148 + "drop " * 148
    wat = f"""(module
      (type $t (func (param i32 i64 f32 f64) (result i32 i64 f32 f64)))
      (memory 1) (table 1 funcref) (elem (i32.const 0) $grandchild)
      (global $g (mut i64) (i64.const 0))
      (func $root (export "root") (param i32 i64 i32) (result i64)
        (local {"i32 " * 17})
        local.get 0 if (result i64)
          local.get 0 i32.const 1 i32.sub local.get 1 local.get 2 call $root
          local.get 0 i64.extend_i32_u i64.xor
        else
          local.get 1 global.set $g
          global.get $g local.get 1 f64.convert_i64_s
          local.get 2 local.get 1 f32.const -0.75 f64.const 2.25 call $child
          f64.mul f64.const -1.25 f64.add i64.reinterpret_f64
          i64.xor global.get $g i64.xor
        end)
      (func $child (param i32 i64 f32 f64) (result f64) (local $sum f64) {locals_}
        local.get 1 i64.const 7 i64.rotl
        local.get 3 local.get 1 f64.convert_i64_s f64.add
        local.get 0 local.get 1 local.get 2 local.get 3 i32.const 0 call_indirect (type $t)
        local.set $sum f64.promote_f32 local.get $sum f64.add
        local.set $sum f64.convert_i64_s local.get $sum f64.add
        local.set $sum f64.convert_i32_u local.get $sum f64.add f64.add
        local.set $sum f64.convert_i64_s local.get $sum f64.add)
      (func $grandchild (type $t) {locals_}
        i32.const 8 local.get 1 i64.store
        local.get 0 if {deep} end
        local.get 1 i64.const 19 i64.add global.set $g
        i32.const 37 local.get 1 i64.const 123 i64.xor
        local.get 2 f32.neg local.get 3 f64.sqrt))"""
    calls = [("root", [n, s, take], None)
             for n in (0, 1, 5, 790, *range(800, 822), *value_edges(810))
             for s in (7, 0xCAFE1234, 0xFFFFFFFFFFFFFFFA) for take in (0, 1)]
    return wat, calls


def adv_leaf_guard():
    """A deep caller may take or skip the leaf, with live operands below its argument."""
    funcs, calls = [], []
    for tag, width in (("depth", 0), ("values", 18)):
        # A loop with a store rules out the ordinary straight-line inliner.
        funcs.append(f"""(func ${tag}_child (param i32) (result i32)
          (local {"i32 " * 80})
          loop
            i32.const 4 local.get 0 i32.store
            local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0
          end local.get 80)""")
        pad = ("(local " + "i32 " * width + ")") if width else ""
        funcs.append(f"""(func ${tag} (export "{tag}") (param i32 i32) (result i32) {pad}
          local.get 0 if (result i32)
            local.get 0 i32.const 1 i32.sub local.get 1 call ${tag} i32.const 1 i32.add
          else
            i32.const 0 i32.const 255 i32.store
            local.get 1 if (result i32)
              i32.const 7 i32.const 2 call ${tag}_child i32.add
            else i32.const 33 end
          end)""")
        for n in (1, *value_edges(817), *DEPTHS):
            calls.extend((tag, [n, take], None) for take in (0, 1))
    return "(module (memory 1) " + " ".join(funcs) + ")", calls


def adv_ir_tail():
    """Parallel parameters, local resets, stack traps and modular accumulators."""
    funcs = ['''(func $swap (export "swap") (param i32 i32 i32) (result i32) (local i32)
        local.get 0 i32.eqz if local.get 1 local.get 3 i32.add return end
        i32.const 19 local.set 3
        local.get 0 i32.const 1 i32.sub local.get 2 local.get 1 call $swap)''',
        '''(func (export "nested") (param i32) (result i32)
        local.get 0 i32.const 7 i32.const 77 call $swap i32.const 1 i32.add)''',
        '''(func $side (export "side") (param i32)
        local.get 0 i32.eqz if return end i32.const 0 local.get 0 i32.store
        local.get 0 i32.const 1 i32.sub call $side return)''']
    calls = []
    for n in (0, 1, 2, 17, *DEPTHS, M32):
        calls += [("swap", [n, 3, 22], None), ("nested", [n], None), ("side", [n], None)]
    for ty in ("i32", "i64"):
        for op in ("add", "mul", "xor", "or", "and", "sub"):
            name = ty + op
            funcs.append(f'''(func ${name} (export "{name}") (param {ty}) (result {ty})
              local.get 0 {ty}.eqz if {ty}.const -7 return end
              local.get 0 {ty}.const -3 {ty}.xor
              local.get 0 {ty}.const 1 {ty}.sub call ${name} {ty}.{op})''')
            calls.extend((name, [n], None) for n in (0, 1, 2, 3, 18, *DEPTHS))
    return "(module (memory 1) " + " ".join(funcs) + ")", calls


def adv_ir_memory_edges():
    """No speculation past traps, shifted addresses or partial memory writes."""
    funcs, calls = [], []
    for ty, size in (("i32", 4), ("i64", 8)):
        for op in ("add", "sub", "xor", "and", "or"):
            for imm in (False, True):
                name = f"update_{ty}_{op}_{int(imm)}"
                rhs = f"{ty}.const -23" if imm else "local.get 1"
                funcs.append(f'''(func (export "{name}") (param i32 {ty} i32)
                  loop local.get 0 local.get 0 {ty}.load offset=3 {rhs} {ty}.{op} {ty}.store offset=3
                    local.get 2 i32.const 1 i32.sub local.tee 2 br_if 0 end)''')
                calls.extend((name, [addr, 45, 5], expected) for addr, expected in (
                    (0, 0), (65533-size, 0), (65534-size, 4), (M32, 4)))
        funcs.append(f'''(func (export "pair{size}") (param i32 {ty} {ty})
          loop i32.const 0 local.get 1 {ty}.store offset={size}
            i32.const 0 local.get 2 {ty}.store
            local.get 0 local.get 1 {ty}.store
            local.get 0 local.get 2 {ty}.store offset={size}
            local.get 0 i32.eqz if i32.const 64 local.set 0 br 1 end end)''')
        calls.extend((f"pair{size}", [addr, 5, 19], None) for addr in (0, 256, 65536-size, M32))
        for off in (65536-size, 65537-size, M32):
            name = f"guarded_{ty}_{off}"
            funcs.append(f'''(func (export "{name}") (param i32 i32) (result {ty}) (local {ty})
              block loop local.get 0 i32.eqz br_if 1
                local.get 1 i32.const 7 i32.and {ty}.load offset={off}
                local.get 2 {ty}.add local.set 2
                local.get 0 i32.const 1 i32.sub local.set 0 br 0 end end local.get 2)''')
            calls.extend((name, [n, addr], None) for n in (0, 5) for addr in (0, 1, 8, M32))
    funcs.append('''(func (export "intervening") (param i32 i32 i32)
      loop local.get 0 local.get 0 i32.load
        local.get 0 i32.const 999 i32.store
        i32.const 7 local.get 1 i32.div_u i32.add i32.store
        local.get 2 i32.const 1 i32.sub local.tee 2 br_if 0 end)''')
    calls.extend(("intervening", [x, y, 4], None) for x in (0, M32) for y in (0, 3))
    for n in (4, 31, 32, 33, 63, 64, 65):
        targets = " ".join(str(int(k % 3 == 0)) for k in range(n))
        funcs.append(f'''(func (export "table{n}") (param i32 i32) (result i32)
          loop local.get 1 i32.const 1 i32.sub local.tee 1 br_if 0 end
          block block local.get 0 br_table {targets} 0 end i32.const 71 return end i32.const 81)''')
        calls.extend((f"table{n}", [x, 3], 0) for x in (0, 1, n-1, n, 32, 63, 64, 128, M32))
    # Equal runs separated by a bit, single ranges and near misses.
    for i, (lo, count, gap) in enumerate(((0, 6, 32), (7, 3, 8), (1, 1, 2), (0, 2, 4),
                                           (4, 5, 8), (3, 5, 11), (1, 31, 0), (0, 64, 0))):
        targets = " ".join(str(int(lo <= k < lo+count or lo+gap <= k < lo+gap+count)) for k in range(64))
        funcs.append(f'''(func (export "runs{i}") (param i32 i32) (result i32)
          loop local.get 1 i32.const 1 i32.sub local.tee 1 br_if 0 end
          block block local.get 0 br_table {targets} 0 end i32.const 17 return end i32.const 19)''')
        calls.extend((f"runs{i}", [x, 2], 0) for x in [*range(66), 128, M32])
    # The exit phi takes a distinct value from each early exit. No copy
    # should execute on the edge continuing the inner loop.
    funcs.append('''(func (export "leave") (param i32 i32 i32) (result i32) (local i32)
      block loop
        local.get 0 local.get 2 i32.add local.tee 3 local.get 1 i32.eq br_if 1
        local.get 3 i32.const 77 i32.xor local.set 3
        local.get 0 local.get 1 i32.eq br_if 1
        local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0
      end end local.get 3)''')
    calls.extend(("leave", [n, x, y], 0) for n in (1, 4, 33) for x in (2, 5, 9, M32) for y in (1, 7, M32))
    funcs.append('''(func (export "exit") (param i32 i32) (result i32)
        loop local.get 1 i32.const 1 i32.sub local.tee 1 br_if 0 end
        local.get 0 if local.get 0 i32.const 37 i32.add return end i32.const 42)''')
    calls.extend(("exit", [x, 3], 0) for x in (0, 1, M32))
    return '(module (memory 1) (data (i32.const 0) "abcdefghijklmno") ' + " ".join(funcs) + ")", calls


def adv_frame_restore():
    # Callee-saved restores and caller-save reloads use single LDRs, and FP
    # spill reloads read the full 64-bit slot. Keep many values of both
    # banks (odd counts, f32 NaN payloads, a >512-byte frame, self tail
    # calls) live across calls whose callees use preserved registers. The
    # NaN payloads are only moved, never computed on (x86 keeps native NaNs).
    def live(prefix, ty, n):
        return " ".join(f"(local ${prefix}{i} {ty})" for i in range(n))
    gp = live("g", "i64", 14)
    fp = live("d", "f64", 9) + " " + live("s", "f32", 9)
    gp_body = " ".join(f"local.get 0 i64.const {i * 7 + 3} i64.mul i64.const {i} i64.rotl local.set $g{i}"
                       for i in range(14))
    gp_sum = "local.get $g0 " + " ".join(f"local.get $g{i} i64.xor" for i in range(1, 14))
    fp_body = " ".join(f"local.get 1 f64.const {i}.75 f64.mul local.set $d{i}" for i in range(9)) + " " + \
        " ".join(f"local.get 0 f32.const {i}.5 f32.add local.set $s{i}" for i in range(9))
    fp_sum = "local.get $d0 " + " ".join(f"local.get $d{i} f64.add" for i in range(1, 9)) + \
        " local.get $s0 " + " ".join(f"local.get $s{i} f32.mul" for i in range(1, 9)) + " f64.promote_f32 f64.add"
    funcs = [f"""(func $leafg (param i64) (result i64) {gp} {gp_body} {gp_sum})""",
             f"""(func $leaff (param f32 f64) (result f64) {fp} {fp_body}
               local.get 1 i64.reinterpret_f64 call $leafg f64.reinterpret_i64 local.set $d4 {fp_sum})"""]
    keep_g = " ".join(f"(local $k{i} i64)" for i in range(9))
    keep_f = " ".join(f"(local $f{i} f32)" for i in range(7)) + " " + " ".join(f"(local $e{i} f64)" for i in range(5))
    init = " ".join(f"local.get 1 i64.const {i + 1} i64.add local.set $k{i}" for i in range(9)) + " " + \
        " ".join(f"local.get 2 f32.reinterpret_i32 local.set $f{i}" for i in range(7)) + " " + \
        " ".join(f"local.get 1 f64.convert_i64_s f64.const {i}.25 f64.add local.set $e{i}" for i in range(5))
    step = " ".join(f"local.get $k{i} local.get $k{(i + 1) % 9} i64.add local.set $k{i}" for i in range(9))
    out = " ".join(f"i32.const {8 * i} local.get $k{i} i64.store" for i in range(9)) + " " + \
        " ".join(f"i32.const {128 + 4 * i} local.get $f{i} f32.store" for i in range(7)) + " " + \
        " ".join(f"i32.const {160 + 8 * i} local.get $e{i} f64.store" for i in range(5))
    funcs.append(f"""(func (export "cross") (param $n i32) (param i64 i32) (result i64 f32 i32 f64)
      (local $acc i64) (local $facc f64) {keep_g} {keep_f}
      {init}
      (loop $hot
        local.get $acc local.get $k3 call $leafg i64.add local.set $acc
        local.get $facc local.get $k2 f32.convert_i64_s local.get $e1 call $leaff f64.add local.set $facc
        {step}
        local.get $n i32.const 1 i32.sub local.tee $n br_if $hot)
      {out}
      local.get $acc local.get $k8 i64.add
      local.get $f6
      local.get $f3 i32.reinterpret_f32
      local.get $facc local.get $e4 f64.add)""")
    # A Tier-1 frame beyond 512 bytes splits its save area from the slots.
    big = " ".join(f"(local $b{i} i64)" for i in range(80))
    binit = " ".join(f"local.get 0 i64.extend_i32_u i64.const {i * 13 + 1} i64.mul local.set $b{i}" for i in range(80))
    bstep = " ".join(f"local.get $b{i} local.get $b{(i + 3) % 80} i64.add local.set $b{i}" for i in range(80))
    bsum = "local.get $b0 " + " ".join(f"local.get $b{i} i64.xor" for i in range(1, 80))
    funcs.append(f"""(func (export "bigframe") (param i32) (result i64) (local $j i32) {big}
      {binit} i32.const 3 local.set $j
      (loop $l {bstep} local.get $b5 call $leafg local.set $b7
        local.get $j i32.const 1 i32.sub local.tee $j br_if $l)
      {bsum})""")
    # Self tail recursion with FP and GP state crossing a non-tail call.
    funcs.append("""(func $tc (export "tail") (param i32 i64 f32 f64) (result i64)
      local.get 0 i32.eqz if local.get 1 local.get 2 i32.reinterpret_f32 i64.extend_i32_u i64.xor
        local.get 3 i64.reinterpret_f64 i64.add return end
      local.get 0 i32.const 1 i32.sub
      local.get 1 local.get 1 call $leafg i64.add
      local.get 2 local.get 2 f32.mul
      local.get 3 local.get 2 local.get 3 call $leaff f64.add
      call $tc)""")
    calls = []
    for n in (1, 2, 7, 33):
        for x in (0, 5, M64):
            for bits in (0x3FC00000, 0x7FA00001, 0xFFC12345, 0x00000001):
                calls.append(("cross", [n, x, bits], "ok"))
    calls.extend(("bigframe", [n], "ok") for n in (0, 1, 9, M32))
    calls.extend(("tail", [n, x, 0x3F800001, 0x3FF0000000000001], "ok") for n in (0, 1, 5, 40) for x in (0, 3, M64))
    return "(module (memory 1) " + "\n".join(funcs) + ")", calls


def adv_cinc_wrap():
    # x + cond -> CINC, x - cond -> SBC/CSETM+ADD where x is a fused
    # i32.wrap_i64 of a 64-bit value with live high bits, as in multiword
    # carry chains: carry' = wrap(p >> 32) + (carry >u lo_sum).
    funcs = []
    calls = []
    conds = {"gtu": "local.get $c local.get $s i32.gt_u", "ltu": "local.get $s local.get $c i32.lt_u",
             "eqz": "local.get $s i32.eqz", "eqz64": "local.get $p i64.eqz", "lts": "local.get $c local.get $s i32.lt_s"}
    for name, cond in conds.items():
        for op in ("add", "sub"):
            for swap in ((False, True) if op == "add" else (False,)):
                hi = "local.get $p i64.const 32 i64.shr_u i32.wrap_i64"
                lo = "local.get $p i32.wrap_i64"
                expr = f"{cond} {hi} i32.{op}" if swap else f"{hi} {cond} i32.{op}"
                fname = f"{name}_{op}{'_sw' if swap else ''}"
                funcs.append(f"""(func (export "{fname}") (param $n i32) (param $x i64) (param $c i32) (result i32)
                  (local $p i64) (local $s i32)
                  (loop $l
                    local.get $x local.get $n i64.extend_i32_u i64.mul local.get $x i64.add local.set $p
                    local.get $c {lo} i32.add local.set $s
                    i32.const 64 local.get $s i32.store
                    {expr} local.set $c
                    local.get $c local.get $s i32.xor local.set $c
                    local.get $x i64.const 1 i64.rotl local.set $x
                    local.get $n i32.const 1 i32.sub local.tee $n br_if $l)
                  local.get $c)""")
                for n in (1, 3, 17):
                    for x in (0, 1, 0xFFFFFFFF, 0xFFFFFFFF00000001, M64, 0x8000000080000000, 0x123456789ABCDEF0):
                        for c in (0, 1, M32):
                            calls.append((fname, [n, x, c], "ok"))
    return "(module (memory 1) " + "\n".join(funcs) + ")", calls


def adv_const_uses():
    # Wide integer constants used only as ALU immediates stay rematerialised
    # (never kept in a register); a constant with any register use is kept.
    # Kept logical masks materialise with one ORR; 0 - x lowers to NEG.
    funcs = []
    calls = []
    consts = {"i64": [0x0101010101010101, 0x8080808080808080, 0x5C5C5C5C5C5C5C5C, 0x7FFFFFF8, 0xFFFFFFFF00000000,
                      0x123456789, 0xFFFFFFFFFFFFF001],
              "i32": [0x7FFFFFF8, 0x00FF00FF, 0x12345, 0xFFFFF001, 0x80000000]}
    n = 0
    for ty, vals in consts.items():
        for c in vals:
            for mix in ("imm", "reg", "both"):
                body = {"imm": f"local.get $x {ty}.const {c} {ty}.and local.get $x {ty}.const {c} {ty}.xor {ty}.add",
                        "reg": f"local.get $x {ty}.const {c} {ty}.mul local.get $x {ty}.const {c} {ty}.sub {ty}.add",
                        "both": f"local.get $x {ty}.const {c} {ty}.or local.get $x {ty}.const {c} {ty}.lt_u "
                                f"{ty}.extend_i32_u {ty}.add" if ty == "i64" else
                                f"local.get $x {ty}.const {c} {ty}.or local.get $x {ty}.const {c} {ty}.lt_u {ty}.add"}[mix]
                name = f"c{n}"
                n += 1
                funcs.append(f"""(func (export "{name}") (param $n i32) (param $x {ty}) (result {ty}) (local $acc {ty})
                  (loop $l
                    local.get $acc {body} {ty}.add local.set $acc
                    {ty}.const 0 local.get $acc {ty}.sub local.get $x {ty}.xor local.set $x
                    local.get $n i32.const 1 i32.sub local.tee $n br_if $l)
                  local.get $acc {ty}.const 0 local.get $x {ty}.sub {ty}.xor)""")
                for it in (1, 5):
                    for x in ((0, 1, M64, 0x8000000000000000, 0x0F0F0F0F0F0F0F0F) if ty == "i64" else (0, 1, M32, 0x80000000, 0x0F0F0F0F)):
                        calls.append((name, [it, x], "ok"))
    return "(module " + "\n".join(funcs) + ")", calls


def adv_dispatch_data():
    """Membership, constant data of every width, and real jump tables with sharing."""
    funcs, calls = [], []
    for j, keys in enumerate(((0, 7, 53, 63), (97, 98, 99, 100), (10, 13, 32, 51),
                              (M32-63, M32-12, M32), (2, 4, 66, 70), (0, 32, 64))):
        tests = [f"local.get 0 i32.const {x} i32.eq" for x in keys]
        tree = tests[0] + "".join(f" {test} i32.or" for test in tests[1:])
        short = " ".join(test + " br_if 0" for test in tests)
        cases = sorted({0, 1, 63, 64, 65, M32, 1 << 31} |
                       {(k+d) & M32 for k in keys for d in (-64, -1, 0, 1, 64, 128)})
        for mode, code in (("or", tree), ("if", f"block {short} i32.const 0 return end i32.const 1"),
                           ("br", f"block {tree} br_if 0 i32.const 0 return end i32.const 1")):
            name = f"set_{mode}_{j}"
            funcs.append(f'(func (export "{name}") (param i32) (result i32) {code})')
            calls.extend((name, [x], 0) for x in cases)
    funcs.append('''(func (export "side") (param i32 i32) (result i32)
        block local.get 0 i32.const 1 i32.eq br_if 0
          local.get 1 i32.load drop
          local.get 0 i32.const 5 i32.eq br_if 0
          local.get 0 i32.const 11 i32.eq br_if 0
          i32.const -1 return end i32.const 9)''')
    calls.extend(("side", [x, 65535], "ok" if x == 1 else "trap") for x in (0, 1, 5, 11))
    for j, (ty, values) in enumerate((
            ("i32", [0, 255, 21, 64, 7, 128, 3]),
            ("i32", [256, 65535, 21, 4096, 0, 1, 9]),
            ("i32", [1 << 31, 255, 65536, M32, 7, 0, 901]),
            ("i64", [1 << 48, M64, 0, 44, M32+1, 7, 1 << 63]),
            ("f32", ["-0", "1", "-4", "nan:0x1234", "7.75", "inf", "-inf"]),
            ("f64", ["-0", "1", "-4", "nan:0x1234", "7.75", "inf", "-inf"]),
            ("i32", list(range(33))))):
        for join in (False, True):
            name = f"lookup_{j}_{int(join)}"
            n = len(values) - 1
            labels = " ".join(str(k if k % 4 != 3 else k-2) for k in range(n)) + f" {n}"
            body = f"block " * len(values) + f"local.get 0 br_table {labels} "
            for v in values:
                body += f"end {ty}.const {v} " + ("br $out " if join else "return ")
            if join:
                body = f"block $out (result {ty}) {body} end"
                if ty.startswith("i"):
                    body += f" {ty}.const 29 {ty}.xor"
            funcs.append(f'(func (export "{name}") (param i32) (result {ty}) {body})')
            calls.extend((name, [x], 0) for x in [*range(n+2), 1 << 31, M32])
    # Signed halfword offsets in both slots of each packed table word.
    for n in (7, 8, 33, 64, 127):
        labels = " ".join(str((k*5) % 7) for k in range(n)) + " 7"
        for bounded in (False, True):
            name = f"jump_{n}_{int(bounded)}"
            key = "local.get 0" + (f" i32.const {n-1} i32.and" if bounded else "")
            body = "block " * 8 + f"{key} br_table {labels} "
            body += " ".join(f"end local.get 1 i32.const {k+2} i32.rotl return" for k in range(8))
            funcs.append(f'(func (export "{name}") (param i32 i32) (result i32) {body})')
            calls.extend((name, [x, 0x783529f4], 0) for x in [*range(n+1), n+32, M32])
    return "(module (memory 1) " + " ".join(funcs) + ")", calls


def adv_simd_crypto():
    """Test both operand orders, arbitrary lane bits, and producers with another user."""
    funcs, calls = [], []
    a, b, c = ["local.get 0 v128.load offset=" + str(16*i) for i in range(3)]
    for j, inner in enumerate((f"{b} {c} v128.xor", f"{b} {c} v128.andnot",
                               f"{b} i32.const 1 i64x2.shl {b} i32.const 63 i64x2.shr_u v128.or",
                               f"{b} i32.const 2 i64x2.shl {b} i32.const 62 i64x2.shr_u v128.or",
                               f"{b} local.tee 1 i32.const 1 i64x2.shl local.get 1 i32.const 63 i64x2.shr_u v128.or",
                               f"{a} {b} v128.xor local.tee 1 {c} v128.xor local.get 1 v128.xor")):
        for side in (0, 1):
            name = f"crypto_{j}_{side}"
            operands = f"{inner} {a}" if side else f"{a} {inner}"
            funcs.append(f'''(func (export "{name}") (param i32) (local v128)
                i32.const 1024 {operands} v128.xor v128.store)''')
            calls.extend((name, [p], "ok" if p+([48, 48, 32, 32, 32, 48][j]) <= 65536 else "trap")
                         for p in (0, 1, 2, 7, 16, 33, 111, 65500, M32))
    funcs.append(f'''(func (export "reuse") (param i32) (local v128)
        i32.const 1024 {a} {b} {c} v128.andnot local.tee 1 v128.xor v128.store
        i32.const 1040 local.get 1 v128.store)''')
    calls.extend(("reuse", [x], 0) for x in (0, 8, 17, 29, 66))
    data = "".join("\\%02x" % ((i * 19 + i*i * 23 + (i >> 2)) & 255) for i in range(192))
    return f'(module (memory 1) (data (i32.const 0) "{data}") ' + " ".join(funcs) + ")", calls


def adv_mul_epu32():
    """i64x2.extmul_{low,high}_i32x4_{s,u} of i8x16.shuffle inputs that pick dwords 0 and 2 of one
    vector (x86_64: one PMULDQ / PMULUDQ on the shuffle source), from either shuffle operand, with
    one or both inputs matching, near-miss masks, and a shuffle that has another user."""
    funcs, calls = [], []
    a, b = ["local.get 0 v128.load offset=" + str(16*i) for i in range(2)]
    lo0 = "0 1 2 3 8 9 10 11"
    masks = {"lo0": f"{lo0} 4 5 6 7 12 13 14 15", "lo1": "16 17 18 19 24 25 26 27 4 5 6 7 12 13 14 15",
             "hi0": f"4 5 6 7 12 13 14 15 {lo0}", "hi1": "1 2 3 4 5 6 7 8 16 17 18 19 24 25 26 27",
             "both": f"{lo0} {lo0}", "miss": "0 1 2 3 8 9 10 12 0 1 2 3 8 9 10 11",
             "d01": "0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15", "rev": "8 9 10 11 0 1 2 3 8 9 10 11 0 1 2 3"}
    for op in ("extmul_low_i32x4_u", "extmul_high_i32x4_u", "extmul_low_i32x4_s", "extmul_high_i32x4_s"):
        for mx, my in (("lo0", "lo0"), ("lo1", "lo0"), ("hi0", "hi1"), ("both", "both"), ("lo0", None),
                       (None, "hi1"), ("miss", "lo0"), ("d01", "rev"), ("rev", "miss")):
            x = f"{a} {b} i8x16.shuffle {masks[mx]}" if mx else a
            y = f"{b} {a} i8x16.shuffle {masks[my]}" if my else b
            name = f"mul_{op}_{mx}_{my}"
            funcs.append(f'''(func (export "{name}") (param i32)
                i32.const 1024 {x} {y} i64x2.{op} v128.store)''')
            calls.extend((name, [q], None) for q in (0, 3, 16, 29, 64, 100))
    funcs.append(f'''(func (export "mul_shared") (param i32) (local v128)
        i32.const 1024 {a} {b} i8x16.shuffle {masks["lo0"]} local.tee 1 {b} {a} i8x16.shuffle {masks["lo1"]}
        i64x2.extmul_low_i32x4_u local.get 1 i64x2.add v128.store
        i32.const 1040 local.get 1 v128.store)''')
    calls.extend(("mul_shared", [q], None) for q in (0, 5, 48))
    # A BlaMka round: x + y + 2 * lo32(x) * lo32(y) per lane.
    funcs.append(f'''(func (export "mul_blamka") (param i32 i32) (result i64) (local v128 v128)
        {a} local.set 2 {b} local.set 3
        block $done loop $l
          local.get 1 i32.eqz br_if $done
          local.get 2 local.get 3 i64x2.add
          local.get 2 local.get 2 i8x16.shuffle {masks["both"]} local.get 3 local.get 3 i8x16.shuffle {masks["both"]}
          i64x2.extmul_low_i32x4_u i32.const 1 i64x2.shl i64x2.add local.tee 2
          local.get 3 v128.xor i32.const 40 i64x2.shl local.get 2 local.get 3 v128.xor i32.const 24 i64x2.shr_u v128.or
          local.set 3
          local.get 1 i32.const 1 i32.sub local.set 1 br $l end end
        local.get 2 i64x2.extract_lane 0 local.get 3 i64x2.extract_lane 1 i64.xor)''')
    calls.extend(("mul_blamka", [q, n], None) for q in (0, 7, 32) for n in (0, 1, 5, 64))
    data = "".join("\\%02x" % ((i * 0x9d + i * i * 7 + 0x80 * ((i >> 3) & 1)) & 255) for i in range(160))
    return f'(module (memory 1) (data (i32.const 0) "{data}") ' + " ".join(funcs) + ")", calls


def adv_lane_pressure():
    """Keccak-f-shaped rounds over 25 i64 (and i32) lanes in locals: far more live values than
    registers, so ALU results and inputs sit in frame slots. Covers ANDN with a spilled
    non-inverted (or inverted, or both) input, constant rotates of spilled values, and spilled
    results whose register operand dies at the operation."""
    funcs, calls = [], []
    rot = [0, 1, 62, 28, 27, 36, 44, 6, 55, 20, 3, 10, 43, 25, 39, 41, 45, 15, 21, 8, 18, 2, 61, 56, 14]
    for ty in ("i64", "i32"):
        width = 64 if ty == "i64" else 32
        load = f"{ty}.load"
        size = 8 if ty == "i64" else 4
        body = [f"local.get 0 {load} offset={k * size} local.set {k + 2}" for k in range(25)]
        rnd = []
        for x in range(5):  # theta parities into locals 27..31
            rnd.append(f"local.get {x + 2} local.get {x + 7} {ty}.xor local.get {x + 12} {ty}.xor "
                       f"local.get {x + 17} {ty}.xor local.get {x + 22} {ty}.xor local.set {x + 27}")
        for x in range(5):
            d = (f"local.get {(x + 4) % 5 + 27} local.get {(x + 1) % 5 + 27} {ty}.const 1 {ty}.rotl {ty}.xor")
            for y in range(5):
                k = x + 5 * y
                rnd.append(f"local.get {k + 2} {d} {ty}.xor {ty}.const {rot[k] % width} {ty}.rotl local.set {k + 2}")
        for y in range(5):  # chi: a ^ (~b & c), in place through 5 temporaries
            for x in range(5):
                rnd.append(f"local.get {5 * y + x + 2} local.set {x + 27}")
            for x in range(5):
                rnd.append(f"local.get {x + 27} local.get {(x + 1) % 5 + 27} {ty}.const -1 {ty}.xor "
                           f"local.get {(x + 2) % 5 + 27} {ty}.and {ty}.xor local.set {5 * y + x + 2}")
        rnd.append(f"local.get 2 local.get 1 {'i64.extend_i32_u' if ty == 'i64' else ''} {ty}.xor local.set 2")
        out = [f"local.get 0 local.get {k + 2} {ty}.store offset={k * size + 256}" for k in range(25)]
        name = f"lanes_{ty}"
        funcs.append(f'''(func (export "{name}") (param i32 i32) (result {ty}) (local {" ".join([ty] * 30)})
            {" ".join(body)}
            block $done loop $l
              local.get 1 i32.eqz br_if $done
              {" ".join(rnd)}
              local.get 1 i32.const 1 i32.sub local.set 1 br $l end end
            {" ".join(out)} local.get 2 local.get 14 {ty}.xor local.get 26 {ty}.add)''')
        calls.extend((name, [q, n], None) for q in (0, 8, 40) for n in (0, 1, 2, 24))
    data = "".join("\\%02x" % ((i * 0x6b + (i >> 2) * 0x3d + 0x11) & 255) for i in range(256))
    return f'(module (memory 1) (data (i32.const 0) "{data}") ' + " ".join(funcs) + ")", calls


# Reduced (wasm-tools shrink) from libsodium's sodium_ip2bin on "2::e": an outer loop header reads a
# preheader reload of a spilled invariant, while an inner loop laid out after every back edge of
# the outer one reuses that register. Its reload copy must span the whole natural loop.
RELOAD_REACH_WAT = """
(module (type (;0;) (func (param i32 i32 i32) (result i32))) (memory (;0;) 17) (global (;0;) (mut i32)
i32.const 35) (export "t" (func 3)) (func (;0;) (type 0) (param i32 i32 i32) (result i32) i32.const 0 )
(func (;1;) (type 0) (param i32 i32 i32) (result i32) (local i32 i32 i32 i32 i32 i32 i32 i32 i32 i32 i32
i32) global.get 0 local.tee 3 global.set 0 local.get 1 local.set 4 block local.get 1 local.get 1
local.get 2 i32.add local.tee 5 i32.ge_u br_if 0 (;@1;) local.get 1 local.set 4 loop local.get 4
i32.load8_u i32.eqz br_if 1 (;@1;) local.get 4 i32.const 1 i32.add local.set 4 local.get 2 i32.const -1
i32.add local.tee 2 br_if 0 (;@2;) end local.get 5 local.set 4 end block block block block block
local.get 1 i32.const 37 local.get 4 local.get 1 i32.sub local.tee 2 call 0 local.tee 6 br_if 0 (;@5;)
local.get 1 i32.eqz br_if 2 (;@3;) local.get 4 local.set 6 br 1 (;@4;) end i32.const -1 local.set 7
local.get 6 i32.const 1 i32.add local.tee 2 local.get 4 i32.ge_u br_if 3 (;@1;) loop block local.get 2
i32.load8_u local.tee 5 i32.const -48 i32.add i32.const 255 i32.and i32.const 10 i32.lt_u br_if 0 (;@6;)
local.get 5 i32.const -65 i32.add i32.const 255 i32.and i32.const 26 i32.lt_u br_if 0 (;@6;) local.get 5
i32.const -45 i32.add i32.const 2 i32.lt_u br_if 0 (;@6;) local.get 5 br_if 5 (;@1;) end local.get 2
i32.const 1 i32.add local.tee 2 local.get 4 i32.ne br_if 0 (;@5;) end local.get 1 i32.const 58 local.get
6 local.get 1 i32.sub call 0 i32.eqz br_if 3 (;@1;) end local.get 3 i64.const 0 i64.store offset=8
local.get 3 i64.const 0 i64.store i32.const -1 local.set 7 local.get 1 local.get 6 i32.ge_u br_if 2
(;@1;) block block local.get 1 br_if 0 (;@5;) br 1 (;@4;) end local.get 1 i32.const 1 i32.add local.tee
4 local.get 6 i32.ge_u br_if 3 (;@1;) local.get 4 i32.load8_u i32.const 58 i32.ne br_if 3 (;@1;)
local.get 3 local.set 4 end local.get 3 i32.const 16 i32.add local.set 8 local.get 3 i32.const 16
i32.add local.set 9 local.get 3 local.set 2 loop local.get 4 local.set 10 local.get 9 local.get 2
i32.sub local.set 5 loop block block local.get 1 local.get 6 i32.ge_u br_if 0 (;@7;) block block block
block block block local.get 1 i32.load8_u local.tee 4 i32.const -46 i32.add br_table 5 (;@8;) 0 (;@13;)
0 (;@13;) 0 (;@13;) 0 (;@13;) 0 (;@13;) 0 (;@13;) 0 (;@13;) 0 (;@13;) 0 (;@13;) 0 (;@13;) 0 (;@13;) 1
(;@12;) 0 (;@13;) end block i32.const 0 local.tee 4 i32.const 10 i32.lt_u br_if 0 (;@13;) local.get 7
i32.const 32 i32.or local.tee 4 i32.const -103 i32.add i32.const -6 i32.lt_u br_if 4 (;@9;) local.get 4
i32.const 0 i32.add local.set 4 end local.get 6 local.get 1 i32.sub local.tee 11 i32.const 1 i32.eq
br_if 2 (;@10;) local.get 1 local.set 12 local.get 1 i32.const 1 i32.add local.tee 13 i32.load8_u
local.tee 7 i32.const -46 i32.add br_table 4 (;@8;) 1 (;@11;) 1 (;@11;) 1 (;@11;) 1 (;@11;) 1 (;@11;) 1
(;@11;) 1 (;@11;) 1 (;@11;) 1 (;@11;) 1 (;@11;) 1 (;@11;) 6 (;@6;) 1 (;@11;) end local.get 1 i32.const 1
i32.add local.set 1 i32.const -1 local.set 7 i32.const 1 br_if 7 (;@4;) br 10 (;@1;) end block local.get
7 i32.const 10 i32.lt_u br_if 0 (;@11;) local.get 7 i32.const 32 i32.or local.tee 7 i32.const 0 i32.add
i32.const -1 local.get 7 i32.const -97 i32.add i32.const 6 i32.lt_u select local.set 12 end i32.const -1
local.set 7 local.get 12 i32.const 0 i32.lt_s br_if 9 (;@1;) local.get 12 local.get 4 i32.const 4
i32.shl i32.or local.set 4 local.get 11 i32.const 2 i32.eq br_if 0 (;@10;) local.get 13 local.set 12
block local.get 1 i32.const 2 i32.add local.tee 14 i32.load8_u local.tee 13 i32.const -46 i32.add
br_table 3 (;@8;) 0 (;@11;) 0 (;@11;) 0 (;@11;) 0 (;@11;) 0 (;@11;) 0 (;@11;) 0 (;@11;) 0 (;@11;) 0
(;@11;) 0 (;@11;) 0 (;@11;) 5 (;@6;) 0 (;@11;) end block local.get 13 i32.extend8_s local.tee 13
i32.const -48 i32.add local.tee 12 i32.const 10 i32.lt_u br_if 0 (;@11;) end local.get 12 br_if 9 (;@1;)
local.get 12 local.get 4 i32.const 4 i32.shl i32.or local.set 4 local.get 11 i32.const 3 i32.eq br_if 0
(;@10;) local.get 14 local.set 12 block local.get 1 local.tee 13 i32.const -46 i32.add br_table 3 (;@8;)
0 (;@11;) 0 (;@11;) 0 (;@11;) 0 (;@11;) 0 (;@11;) 0 (;@11;) 0 (;@11;) 0 (;@11;) 0 (;@11;) 0 (;@11;) 0
(;@11;) 5 (;@6;) 0 (;@11;) end block local.get 13 i32.extend8_s local.tee 13 i32.const -48 i32.add
local.tee 12 i32.const 10 i32.lt_u br_if 0 (;@11;) end local.get 12 i32.const 0 i32.lt_s br_if 9 (;@1;)
local.get 11 i32.const 4 i32.eq br_if 0 (;@10;) local.get 14 local.set 12 local.get 1 i32.const 4
i32.add i32.load8_u local.tee 11 i32.const 58 i32.eq br_if 4 (;@6;) i32.const 1 i32.const 46 i32.eq
br_if 2 (;@8;) br 9 (;@1;) end block local.get 5 i32.const 2 i32.ge_s br_if 0 (;@10;) i32.const -1
local.set 7 br 9 (;@1;) end local.get 2 local.get 4 i32.const 8 i32.shl local.get 4 i32.const 65280
i32.and i32.const 8 i32.shr_u i32.or i32.store16 align=1 local.get 2 i32.const 2 i32.add local.set 2 br
2 (;@7;) end i32.const -1 local.set 7 br 7 (;@1;) end i32.const -1 local.set 7 local.get 5 i32.const 4
i32.lt_s br_if 6 (;@1;) local.get 1 i32.eqz br_if 6 (;@1;) local.get 2 local.set 2 end block block
local.get 10 i32.eqz br_if 0 (;@8;) block local.get 2 local.get 8 i32.ne br_if 0 (;@9;) i32.const -1
local.set 7 br 8 (;@1;) end block local.get 2 local.get 10 i32.sub local.tee 4 i32.eqz br_if 0 (;@9;)
local.get 8 local.get 4 i32.sub local.get 10 local.get 4 memory.copy end local.get 2 br_if 1 (;@7;)
local.get 10 i32.const 0 local.get 4 memory.fill br 1 (;@7;) end local.get 2 local.get 8 i32.eq br_if 0
(;@7;) i32.const -1 local.set 7 br 6 (;@1;) end local.get 0 local.get 3 i64.load offset=8 i64.store
offset=8 align=1 local.get 0 local.get 3 i64.load i64.store align=1 br 4 (;@2;) end i32.const -1
local.set 7 local.get 5 i32.const 2 i32.lt_s br_if 4 (;@1;) local.get 2 local.get 2 i32.store16 align=1
local.get 5 i32.const -2 i32.add local.set 5 local.get 2 i32.const 2 i32.add local.set 2 local.get 12
i32.const 2 i32.add local.tee 1 local.get 6 i32.lt_u br_if 0 (;@5;) br 4 (;@1;) end end end block
local.get 1 local.get 4 local.get 3 call 2 br_if 0 (;@3;) i32.const -1 local.set 7 br 2 (;@1;) end
local.get 0 i64.const 0 i64.store align=1 local.get 0 local.get 0 i32.store offset=8 align=1 local.get 0
local.get 3 i32.load i32.store align=1 end i32.const 0 local.set 7 end local.get 3 i32.const 16 i32.add
global.set 0 local.get 7 ) (func (;2;) (type 0) (param i32 i32 i32) (result i32) unreachable ) (func
(;3;) (type 0) (param i32 i32 i32) (result i32) i32.const 0 local.get 1 i32.const 124538727 call 1 )
(data (;0;) (i32.const 1024) "2::e") )
"""


def adv_reload_reach():
    """A split reload copy at a loop preheader that must stay live through nested loop blocks
    laid out after the outer loop's latches (lime1/wide codecs: sodium_ip2bin)."""
    calls = [("t", [a, 1024, n], None) for a in (0, 2048, 4096, 60000) for n in (2, 4, 9, 11, 30)]
    return RELOAD_REACH_WAT, calls


def _data(n, mul=37, add=11, sq=0):
    return "".join("\\%02x" % ((i * mul + i * i * sq + add) & 255) for i in range(n))


def adv_unswitch():
    """Loop-invariant tests in a loop header, with either arm empty, arms that write the tested
    local (no unswitching), a latch that writes it, traps in an arm and nested loops."""
    funcs, calls = [], []
    shapes = {
        # name: (header test, then-arm, else-arm, latch extra)
        "both": ("local.get 2", "local.get 4 local.get 3 i32.load8_u i32.add local.set 4",
                 "local.get 4 local.get 3 i32.load8_u i32.const 3 i32.mul i32.xor local.set 4", ""),
        "then": ("local.get 2 i32.const 1 i32.and", "local.get 4 local.get 3 i32.load8_u i32.add local.set 4", "", ""),
        "else": ("local.get 2 i32.const 3 i32.eq", "", "local.get 4 local.get 3 i32.load16_u i32.sub local.set 4", ""),
        "store": ("local.get 2 i32.eqz", "local.get 3 i32.const 4096 i32.add local.get 4 i32.store8",
                  "local.get 4 local.get 3 i32.load8_s i32.add local.set 4", ""),
        "writes": ("local.get 2", "local.get 2 i32.const 1 i32.sub local.set 2 local.get 4 i32.const 5 i32.add local.set 4",
                   "local.get 4 i32.const 7 i32.mul local.set 4", ""),
        "latch": ("local.get 2 i32.const 2 i32.and", "local.get 4 i32.const 1 i32.add local.set 4",
                  "local.get 4 i32.const 9 i32.xor local.set 4", "local.get 2 local.get 4 i32.xor local.set 2"),
        "select": ("local.get 2 local.get 5 local.get 2 i32.const 4 i32.gt_u select",
                   "local.get 4 local.get 3 i32.load i32.add local.set 4",
                   "local.get 4 local.get 3 i32.load8_u i32.add local.set 4", ""),
    }
    for name, (test, yes, no, latch) in shapes.items():
        arms = f"{test} if {yes} else {no} end" if no else f"{test} if {yes} end"
        funcs.append(f'''(func (export "unswitch_{name}") (param i32 i32 i32) (result i32) (local i32 i32 i32)
          local.get 0 local.set 3 local.get 2 i32.const 17 i32.add local.set 5
          loop $l
            {arms}
            {latch}
            local.get 3 i32.const 1 i32.add local.tee 3 local.get 1 i32.lt_u br_if $l
          end local.get 4 i32.const 4096 i32.load i32.add)''')
        for start, end in ((0, 1), (0, 9), (3, 40), (65530, 65536), (65533, 65540), (100, 50)):
            for mode in (0, 1, 2, 3, 7, 0xFFFFFFFF):
                calls.append((f"unswitch_{name}", [start, end, mode], None))
    funcs.append('''(func (export "unswitch_nested") (param i32 i32 i32) (result i32) (local i32 i32 i32)
      loop $o
        i32.const 0 local.set 3
        loop $l
          (if (local.get 2) (then (local.set 4 (i32.add (local.get 4) (local.get 3))))
                            (else (local.set 4 (i32.xor (local.get 4) (local.get 5)))))
          local.get 3 i32.const 1 i32.add local.tee 3 local.get 1 i32.lt_u br_if $l
        end
        local.get 2 i32.const 1 i32.shr_u local.set 2
        local.get 5 i32.const 1 i32.add local.tee 5 local.get 0 i32.lt_u br_if $o
      end local.get 4)''')
    for outer, inner, mode in ((1, 1, 0), (3, 5, 6), (4, 9, 1), (8, 3, 0xFF)):
        calls.append(("unswitch_nested", [outer, inner, mode], None))
    data = '(data (i32.const 0) "' + _data(256) + '") (data (i32.const 65400) "' + _data(136, 13, 5) + '")'
    return "(module (memory 1) " + data + " " + " ".join(funcs) + ")", calls


def adv_multi_acc():
    """Integer reductions split across 2 or 4 accumulators: every associative operation in both
    widths, up and down counters with every exit test, trips around the unroll guard, wrap of the
    counter, traps in any copy, and bodies where the accumulator escapes (not split)."""
    funcs, calls = [], []
    ops = [("i32", o) for o in ("add", "mul", "and", "or", "xor")] + [("i64", o) for o in ("add", "mul", "and", "or", "xor")]
    init = {"add": 5, "mul": 3, "and": -1, "or": 0x10, "xor": 0x55}
    loads = {"i32": ("i32.load", 4), "i64": ("i64.load", 8)}
    for ty, op in ops:
        load, width = loads[ty]
        name = f"acc_{ty}_{op}"
        # Up counter, lt_u exit; data read at base + i * width; extra copy-free side load.
        funcs.append(f'''(func (export "{name}_up") (param i32 i32 i32) (result {ty}) (local {ty})
          {ty}.const {init[op]} local.set 3
          loop $l
            local.get 3 local.get 0 local.get 2 i32.const {width.bit_length() - 1} i32.shl i32.add {load} {ty}.{op} local.set 3
            local.get 2 i32.const 1 i32.add local.tee 2 local.get 1 i32.lt_u br_if $l
          end local.get 3)''')
        for base in (0, 3, 65536 - 16 * width, 65536 - 5 * width):
            for start, end in ((0, 0), (0, 1), (0, 3), (0, 4), (0, 5), (0, 8), (0, 9), (2, 13), (7, 17), (5, 3)):
                calls.append((f"{name}_up", [base, end, start], None))
        # Down counter driven by br_if on the value itself (eqz exit), pointer advanced by 8.
        funcs.append(f'''(func (export "{name}_down") (param i32 i32) (result {ty}) (local {ty})
          {ty}.const {init[op]} local.set 2
          loop $l
            local.get 0 {ty}.load8_u local.get 2 {ty}.{op} local.set 2
            local.get 0 i32.const 3 i32.add local.set 0
            local.get 1 i32.const 1 i32.sub local.tee 1 br_if $l
          end local.get 2)''')
        for base in (0, 11, 65536 - 30):
            for n in (1, 2, 4, 5, 8, 9, 10, 13):
                calls.append((f"{name}_down", [base, n], None))
    # Exit tests: gt_u down counter with step 2, ne up counter with step 3 that wraps, le_u.
    for cmp, step, kind in (("gt_u", -2, "down"), ("ne", 3, "up"), ("le_u", 1, "up"), ("ge_u", -1, "down"), ("ne", -1, "down")):
        name = f"acc_exit_{cmp}_{kind}_{abs(step)}"
        funcs.append(f'''(func (export "{name}") (param i32 i32) (result i32) (local i32)
          loop $l
            local.get 2 local.get 0 i32.const 255 i32.and i32.load8_u i32.add local.set 2
            local.get 0 i32.const {step} i32.add local.tee 0 local.get 1 i32.{cmp} br_if $l
          end local.get 2 local.get 0 i32.const 16 i32.shl i32.xor)''')
        for start, end in ((0, 0), (0, 12), (1, 12), (3, 30), (40, 10), (41, 10), (0xFFFFFFF0, 8),
                           (0xFFFFFFFE, 2), (0xFFFFFFFA, 0xFFFFFFFF), (2, 0xFFFFFFF4), (9, 9)):
            x, trips = start, 0
            while trips < 4096:  # skip exits that need about 2^32 iterations
                x, trips = (x + step) & M32, trips + 1
                if not {"gt_u": x > end, "ne": x != end, "le_u": x <= end, "ge_u": x >= end}[cmp]:
                    break
            if trips < 4096:
                calls.append((name, [start, end], None))
    # The accumulator escapes: stored, read twice, tested by the exit, or used by another local.
    for name, body in (
            ("stored", "local.get 2 local.get 0 i32.load8_u i32.add local.set 2 local.get 0 i32.const 4096 i32.add local.get 2 i32.store"),
            ("twice", "local.get 2 local.get 2 i32.const 1 i32.shl local.get 0 i32.load8_u i32.add i32.add local.set 2"),
            ("other", "local.get 2 local.get 0 i32.load8_u i32.add local.set 2 local.get 3 local.get 2 i32.xor local.set 3"),
            ("prefix", "local.get 0 i32.load8_u local.get 2 i32.add local.set 2 local.get 2 i32.const 1 i32.and local.get 3 i32.add local.set 3"),
            ("trap", "local.get 2 i32.const 1000 local.get 0 i32.load8_u i32.const 7 i32.sub i32.div_u i32.add local.set 2"),
            ("global", "local.get 2 local.get 0 i32.load8_u i32.add local.set 2 global.get 0 i32.const 1 i32.add global.set 0"),
            ("mixed", "local.get 2 local.get 0 i32.load8_u i32.add local.set 2 local.get 3 local.get 0 i32.load8_u i32.mul local.set 3")):
        funcs.append(f'''(func (export "acc_{name}") (param i32 i32) (result i32) (local i32 i32)
          i32.const 1 local.set 3
          loop $l
            {body}
            local.get 0 i32.const 1 i32.add local.tee 0 local.get 1 i32.lt_u br_if $l
          end local.get 2 local.get 3 i32.const 8 i32.shl i32.xor global.get 0 i32.xor)''')
        for start, end in ((0, 1), (0, 9), (2, 40), (65530, 65536), (65531, 65540)):
            calls.append((f"acc_{name}", [start, end], None))
    data = '(data (i32.const 0) "' + _data(512, 29, 3, 7) + '") (data (i32.const 65280) "' + _data(256, 41, 9, 5) + '")'
    return "(module (memory 1) (global (mut i32) (i32.const 0)) " + data + " " + " ".join(funcs) + ")", calls


def adv_host_iv():
    """Native pointer induction variables: every access width, shifts 0..3, invariant bases,
    biases and memarg offsets, all exit tests, bounds that reach 2^32, and traps in the last
    iteration so that partial stores (post-indexed or paired) are compared too."""
    funcs, calls = [], []
    widths = (("i32.load8_u", "i32.store8", "i32", 0), ("i32.load16_s", "i32.store16", "i32", 1),
              ("i32.load", "i32.store", "i32", 2), ("i64.load", "i64.store", "i64", 3),
              ("f32.load", "f32.store", "f32", 2), ("f64.load", "f64.store", "f64", 3))
    for load, store, ty, s in widths:
        for cmp in ("lt_u", "le_u", "ne"):
            for bias in (0, 1):
                name = f"iv_{load.replace('.', '_')}_{cmp}_{bias}"
                addr = f"local.get 3 i32.const {bias} i32.add i32.const {s} i32.shl local.get 0 i32.add" if s else \
                       f"local.get 0 local.get 3 i32.const {bias} i32.add i32.add"
                funcs.append(f'''(func (export "{name}") (param i32 i32 i32 i32) (result i32) (local {ty})
                  loop $l
                    {addr} local.get 1 i32.add
                    {addr} {load} offset=8 local.get 4 {ty}.{'add' if ty[0] == 'i' else 'sub'} local.tee 4
                    {store} offset=16
                    local.get 3 i32.const 1 i32.add local.tee 3 local.get 2 i32.{cmp} br_if $l
                  end local.get 3)''')
                for base, delta, end, start in ((0, 4096, 12, 0), (5, 4096, 31, 3), (64, 128, 64, 0), (0, 0, 9, 9),
                                                (65536 - 160, 32, 18, 0), (65536 - 96 - (8 << s), 0, 600, 0),
                                                (0, 1, 0xFFFFFFFF, 0xFFFFFFF0), (1, 2, 40, 39)):
                    if cmp == "ne" and start >= end:
                        continue
                    calls.append((name, [base, delta, end, start], None))
    # Pairs of adjacent loads and stores through one pointer, and a step of two elements.
    for ty, w in (("i32", 4), ("i64", 8), ("f32", 4), ("f64", 8)):
        for step in (1, 2):
            name = f"pair_{ty}_{step}"
            funcs.append(f'''(func (export "{name}") (param i32 i32 i32) (result i32) (local i32 {ty} {ty})
              loop $l
                local.get 3 i32.const {w.bit_length() - 1} i32.shl local.get 0 i32.add {ty}.load local.set 4
                local.get 3 i32.const {w.bit_length() - 1} i32.shl local.get 0 i32.add {ty}.load offset={w} local.set 5
                local.get 3 i32.const {w.bit_length() - 1} i32.shl local.get 1 i32.add local.get 5 {ty}.store
                local.get 3 i32.const {w.bit_length() - 1} i32.shl local.get 1 i32.add local.get 4 {ty}.store offset={w}
                local.get 3 i32.const {2 * step} i32.add local.tee 3 local.get 2 i32.lt_u br_if $l
              end local.get 3)''')
            for src, dst, end in ((0, 4096, 16), (3, 4099, 33), (0, 8, 64), (8, 0, 64), (65536 - 64, 4096, 8),
                                  (4096, 65536 - 56, 8), (0, 65536 - 8 * w, 16), (100, 200, 1)):
                calls.append((name, [src, dst, end], None))
    # Down counters and steps the transformation refuses still run exactly.
    funcs.append('''(func (export "iv_down") (param i32 i32) (result i32) (local i32)
      loop $l
        local.get 0 i32.const 2 i32.shl local.get 0 i32.const 2 i32.shl i32.load offset=4 i32.const 1 i32.add i32.store offset=4096
        local.get 0 i32.const 1 i32.sub local.tee 0 local.get 1 i32.gt_u br_if $l
      end local.get 0)''')
    for start, end in ((10, 0), (16383, 16370), (3, 5), (16384, 16380)):
        calls.append(("iv_down", [start, end], None))
    data = '(data (i32.const 0) "' + _data(1024, 23, 7, 11) + '") (data (i32.const 65024) "' + _data(512, 17, 3, 1) + '")'
    return "(module (memory 1) " + data + " " + " ".join(funcs) + ")", calls


def adv_dominating_access():
    """A load hoisted out of a loop on the strength of an earlier access through the same address:
    narrower, equal and wider earlier accesses, conditional loads that must not trap, and stores
    in the loop that may or may not overlap the hoisted address."""
    funcs, calls = [], []
    for first, inner, off in (("i32.load", "i32.load", 0), ("i32.load8_u", "i32.load", 0), ("i64.load", "i32.load", 4),
                              ("i32.load16_u", "i32.load16_u", 2), ("i32.load", "i32.load", 8)):
        name = f"dom_{first.replace('.', '_')}_{inner.replace('.', '_')}_{off}"
        funcs.append(f'''(func (export "{name}") (param i32 i32 i32) (result i32) (local i32 i32)
          local.get 0 {first} {'i32.wrap_i64' if first.startswith('i64') else ''} local.set 4
          loop $l
            (if (i32.and (local.get 3) (local.get 2))
              (then (local.set 4 (i32.add (local.get 4) ({inner} offset={off} (local.get 0))))))
            (i32.store8 offset=4096 (local.get 3) (local.get 4))
            local.get 3 i32.const 1 i32.add local.tee 3 local.get 1 i32.lt_u br_if $l
          end local.get 4)''')
        for p in (0, 3, 4096, 4100, 65528, 65532, 65534, 65535):
            for mask in (0, 1, 3):
                calls.append((name, [p, 6, mask], None))
    data = '(data (i32.const 0) "' + _data(64, 59, 1, 3) + '") (data (i32.const 65472) "' + _data(64, 7, 13) + '")'
    return "(module (memory 1) " + data + " " + " ".join(funcs) + ")", calls


def adv_flag_reuse():
    """Branches whose zero test is folded into the flags of the preceding add or sub, and compares
    scheduled next to their select across constant materializations."""
    funcs, calls = [], []
    for ty in ("i32", "i64"):
        for op in ("add", "sub"):
            for form in ("value", "eqz", "ne0", "eq0"):
                test = {"value": "", "eqz": f"{ty}.eqz", "ne0": f"{ty}.const 0 {ty}.ne", "eq0": f"{ty}.const 0 {ty}.eq"}[form]
                if ty == "i64" and form == "value":
                    test = f"{ty}.const 0 {ty}.ne"
                name = f"flag_{ty}_{op}_{form}"
                funcs.append(f'''(func (export "{name}") (param {ty} {ty} i32) (result {ty}) (local {ty})
                  block $out
                  loop $l
                    local.get 0 local.get 1 {ty}.{op} local.tee 3 {test}
                    if local.get 0 {ty}.const 1 {ty}.add local.set 0 end
                    local.get 0 {ty}.const 3 {ty}.add local.set 0
                    local.get 0 local.get 1 {ty}.{op} {test} br_if $out
                    local.get 2 i32.const 1 i32.sub local.tee 2 br_if $l
                  end end local.get 3)''')
                for a, b in ((0, 0), (1, 1), (5, 2), (0, 0xFFFFFFFF), (0x80000000, 0x80000000), (7, 0xFFFFFFF9), (2, 5)):
                    if ty == "i64":
                        a, b = a | (a << 32), b | ((b ^ 1) << 32)
                    calls.append((name, [a, b, 4], None))
    for k, (x, y) in enumerate(((0x12345, 0x6789A), (0, 1), (-1, 0x7FFF0000), (0xABCDEF01, 0x10000))):
        funcs.append(f'''(func (export "csel_{k}") (param i32 i32) (result i32)
          (select (i32.const {x}) (i32.const {y}) (i32.lt_s (local.get 0) (local.get 1))))''')
        funcs.append(f'''(func (export "csel_wide_{k}") (param i64 i64) (result i64)
          (select (i64.const {x * 0x100000001}) (i64.const {y}) (i64.ge_u (local.get 0) (local.get 1))))''')
        for a, b in ((0, 0), (1, 2), (2, 1), (0x80000000, 1), (0xFFFFFFFF, 0)):
            calls.append((f"csel_{k}", [a, b], None))
            calls.append((f"csel_wide_{k}", [a << 20, b << 31], None))
    return "(module " + " ".join(funcs) + ")", calls


def adv_modular_steps():
    """Address chains with unknown or wrapping strides (src/ir_lsr.clvr): every link on either side,
    symbolic and constant multipliers, sums that wrap 2^32 back into the memory, several streams of
    one shape, unrolled bodies with and without exits, live chain values and traps in mid-loop."""
    funcs, calls = [], []
    i, base, m = "(local.get 4)", "(local.get 1)", "(local.get 2)"
    chains = {
        "row": f"(i32.shl (i32.add {base} {i}) (i32.const 2))",
        "col": f"(i32.shl (i32.add (i32.mul {i} {m}) {base}) (i32.const 2))",
        "swap": f"(i32.add {base} (i32.mul {m} (i32.sub {i} (i32.const 3))))",
        "down": f"(i32.shl (i32.sub {base} {i}) (i32.const 2))",
        "mulc": f"(i32.add (i32.mul (i32.add {i} (i32.const 5)) (i32.const 12)) {base})",
        "deep": f"(i32.sub {base} (i32.mul (i32.shl (i32.sub {m} {i}) (i32.const 1)) {m}))",
        "zero": f"(i32.shl (i32.mul {i} {m}) (i32.const 31))",
    }
    ends = {"lt": "(i32.lt_u {n} (local.get 3))", "ne": "(i32.ne {n} (local.get 3))"}
    for name, addr in chains.items():
        for step in (1, 3):
            nxt = f"(local.tee 4 (i32.add {i} (i32.const {step})))"
            for cmp in ("lt", "ne") if step == 1 else ("lt",):
                br = "(br_if $l " + ends[cmp].format(n=nxt) + ")"
                bodies = {
                    # A sum: split accumulators, unrolled without exits.
                    "sum": f"(local.set 5 (i32.add (local.get 5) (i32.mul (i32.load {addr}) (i32.load offset=4096 {addr}))))",
                    # An ordered hash: unrolled with every exit.
                    "hash": f"(local.set 5 (i32.xor (i32.rotl (local.get 5) (i32.const 5)) (i32.load offset=64 {addr})))",
                    # Stores: a trap leaves the earlier ones visible.
                    "store": f"(i32.store offset=128 {addr} (i32.add {i} (local.get 5))) (local.set 5 (i32.add (i32.load offset=132 {addr}) (local.get 5)))",
                    # The address is itself a result.
                    "live": f"(local.set 6 {addr}) (local.set 5 (i32.xor (i32.add (i32.load8_u (local.get 6)) (i32.mul (local.get 5) (i32.const 33))) (local.get 6)))",
                    # Neighbours of one stream at several distances.
                    "near": " ".join(f"(local.set 5 (i32.add (i32.rotl (local.get 5) (i32.const 7)) (i32.load offset=512 {addr.replace(i, f'(i32.sub {i} (i32.const {d}))')})))" for d in (15, 2, 16, 7))
                            + f" (i32.store offset=512 {addr} (local.get 5))",
                }
                for kind, body in bodies.items():
                    f = f"mod_{name}_{step}_{cmp}_{kind}"
                    funcs.append(f'''(func (export "{f}") (param i32 i32 i32 i32) (result i32) (local i32 i32 i32)
                      (local.set 4 (local.get 0))
                      (loop $l {body} {br})
                      (i32.xor (i32.xor (local.get 5) (local.get 6)) (local.get 4)))''')
                    top = 1 << 32
                    for start, b, mul, trips in ((0, 0, 24, 24), (1, 100, 7, 1), (16, 40, 4, 48), (3, 900, 8, 6), (0, 16000, 12, 300),
                                                 (top - 6, 200, 4, 5), (5, top - 5, 16, 9), (40, 400, top - 4, 37), (2, 0x40000010, 1, 11),
                                                 (0, 3, 0, 13), (100, 64, 0x10001, 30), (7, 5000, 0x80000004, 10)):
                        end = start + step * trips
                        if end < top:
                            calls.append((f, [start, b, mul, end], None))
    init = "".join(f"\\{(k * 37 + (k >> 5)) & 255:02x}" for k in range(8192))
    return f'(module (memory 1) (data (i32.const 0) "{init}") {" ".join(funcs)})', calls


def adv_host_iv_bounded():
    """Native pointer loops the static proof accepts: constant or masked origins and ends, an
    invariant masked base, unrolled bodies (a chain of increments) and large bodies, every exit
    test, and ends past the memory so the trap and the partial stores before it are compared."""
    funcs, calls = [], []
    shapes = (("i32.load", "i32.store", 2), ("i64.load", "i64.store", 3), ("i32.load16_u", "i32.store16", 1),
              ("i32.load8_u", "i32.store8", 0), ("f64.load", "f64.store", 3))
    for load, store, s in shapes:
        ty = load.split(".")[0]
        acc = f"local.get 4 {ty}.const 3 {ty}.mul" if ty[0] == "i" else f"local.get 4 {ty}.const 0.5 {ty}.mul"
        for big in (False, True):
            for cmp in ("lt_u", "le_u", "ne"):
                for step in (1, 2):
                    name = f"ivb_{load.replace('.', '_')}_{cmp}_{step}_{int(big)}"
                    addr = f"local.get 1 local.get 2 i32.const {s} i32.shl i32.add"
                    extra = ""
                    if big:  # too large for the small-loop unroller
                        extra = " ".join(f"{addr} {load} offset={24 + 8 * k} local.get 4 {ty}.add local.set 4" for k in range(6))
                        extra += f" {addr} local.get 4 {store} offset=4096"
                    funcs.append(f'''(func (export "{name}") (param i32 i32 i32 i32) (result i32) (local {ty})
                      local.get 1 i32.const 4095 i32.and local.set 1
                      local.get 0 i32.const 0xFFFF i32.and local.set 2
                      local.get 3 i32.const 0x1FFFF i32.and local.set 3
                      loop $l
                        {addr} {acc} {addr} {load} offset=8 {ty}.add local.tee 4 {store} offset=16
                        {extra}
                        local.get 2 i32.const {step} i32.add local.tee 2 local.get 3 i32.{cmp} br_if $l
                      end local.get 2)''')
                    limit = 65536 >> s
                    for start, mask, base, end in ((0, 0, 0, 64), (0, 0, 7, 16), (3, 0, 0, 101), (0, 0, 0, limit - 8),
                                                   (limit - 48, 0, 0, limit + 8), (0, 0, 4000, limit - 1000),
                                                   (5, 0, 1, 9), (0x10007, 0, 0, 0x2001F), (0, 0, 0, 1), (9, 0, 3, 4)):
                        trips, x, end = 0, start & 0xFFFF, end & 0x1FFFF
                        while trips < 20000:
                            x, trips = (x + step) & M32, trips + 1
                            if not {"lt_u": x < end, "le_u": x <= end, "ne": x != end}[cmp]:
                                break
                        if trips < 20000:
                            calls.append((name, [start, base, mask, end], None))
    # Constant trips: the unroller emits one block per group of copies and no exit in between.
    for load, store, s in shapes:
        ty = load.split(".")[0]
        limit = 65536 >> s
        for cmp in ("lt_u", "le_u", "ne"):
            for start, end, step in ((0, 64, 1), (3, 1003, 2), (limit - 64, limit, 1), (limit - 60, limit + 4, 4), (0, 6, 3)):
                name = f"ivc_{load.replace('.', '_')}_{cmp}_{start}_{end}_{step}"
                addr = f"local.get 0 local.get 1 i32.const {s} i32.shl i32.add"
                funcs.append(f'''(func (export "{name}") (param i32) (result i32) (local i32 {ty})
                  local.get 0 i32.const 4095 i32.and local.set 0
                  i32.const {start} local.set 1
                  loop $l
                    {addr} {addr} {load} offset=4 local.get 2 {ty}.{"mul" if ty[0] == "i" else "add"} {ty}.const 7 {ty}.add local.tee 2 {store} offset=8192
                    local.get 1 i32.const {step} i32.add local.tee 1 i32.const {end} i32.{cmp} br_if $l
                  end local.get 1)''')
                for base in (0, 4, 4095, 65535):
                    calls.append((name, [base], None))
    # Bodies too large to unroll: the final access folds the pointer update (post-index at
    # offset 0, pre-index at offset == stride, and pairs), also when that access traps.
    mix = " ".join(f"(local.set 2 (i32.xor (i32.rotl (local.get 2) (i32.const {k + 1})) (i32.load offset={4096 + 4 * k} (local.get 3))))"
                   for k in range(14))
    for load, store, s in shapes + (("f32.load", "f32.store", 2),):
        ty = load.split(".")[0]
        w = 1 << s
        limit = 65536 >> s
        conv = {"i32": "(local.get 2)", "i64": "(i64.extend_i32_u (local.get 2))",
                "f32": "(f32.convert_i32_u (local.get 2))", "f64": "(f64.convert_i32_u (local.get 2))"}[ty]
        for form in ("post", "pre", "pair", "load"):
            last = {"post": f"({store} (local.get 3) {conv})",
                    "pre": f"({store} offset={w} (local.get 3) {conv})",
                    "pair": f"({store} offset=8192 (local.get 3) {conv}) ({store} offset={8192 + w} (local.get 3) {conv})",
                    "load": f"(local.set 2 (i32.add (local.get 2) ({ty}.ne ({load} offset={w} (local.get 3)) {conv})))"}[form]
            for start, end in ((0, 200), (0, 201), (limit - 300, limit - 1), (limit - 40, limit + 3), (limit - 41, limit + 3)):
                name = f"ivw_{load.replace('.', '_')}_{form}_{start}_{end}"
                funcs.append(f'''(func (export "{name}") (param i32) (result i32) (local i32 i32 i32)
                  i32.const {start} local.set 1 local.get 0 local.set 2
                  (loop $l
                    (local.set 3 (i32.shl (local.get 1) (i32.const {s})))
                    {mix}
                    {last}
                    (br_if $l (i32.lt_u (local.tee 1 (i32.add (local.get 1) (i32.const 1))) (i32.const {end}))))
                  local.get 2)''')
                calls.extend((name, [x], None) for x in (0, 0x9E3779B9))
    # Not unrolled at all: the pointer update folds into a post-indexed final access.
    for load, store, s in shapes:
        ty = load.split(".")[0]
        limit = 65536 >> s
        conv = {"i32": "(local.get 2)", "i64": "(i64.extend_i32_u (local.get 2))", "f64": "(f64.convert_i32_u (local.get 2))"}[ty]
        body = " ".join(f"(local.set 2 (i32.xor (i32.rotl (local.get 2) (i32.const {k + 1})) "
                        f"(i32.load offset={4096 + 4 * k} (i32.shl (local.get 1) (i32.const {s})))))" for k in range(14))
        for start, end in ((0, 1000), (limit - 900, limit), (limit - 900, limit + 1)):
            name = f"ivp_{load.replace('.', '_')}_{start}_{end}"
            funcs.append(f'''(func (export "{name}") (param i32) (result i32) (local i32 i32)
              i32.const {start} local.set 1 local.get 0 local.set 2
              (loop $l
                {body}
                ({store} (i32.shl (local.get 1) (i32.const {s})) {conv})
                (br_if $l (i32.lt_u (local.tee 1 (i32.add (local.get 1) (i32.const 1))) (i32.const {end}))))
              local.get 2)''')
            calls.extend((name, [x], None) for x in (0, 0x9E3779B9))
    data = '(data (i32.const 0) "' + "".join("\\%02x" % ((i * 53 + 17) & 255) for i in range(2048)) + '")'
    return "(module (memory 1) " + data + " " + " ".join(funcs) + ")", calls


def adv_f64_lanes():
    """Two-lane f64 loops (FSQRT.2D / FDIV.2D / FMUL.2D on ARM64, VSQRTPD / VDIVPD on x86_64) over NaN
    payloads (quiet, signalling, negative), +-0, +-inf, subnormals and negative square roots;
    a * b + a must not contract to a fused multiply-add. The output overlaps an input exactly, one
    lane ahead or behind, or not at all, so the runtime overlap check picks either loop."""
    import struct as _st
    rng = random.Random(0xF64)
    specials = [0x7FF8000000000000, 0x7FF0000000000001, 0xFFF8000000000123, 0x7FF4000000000000,
                0x0000000000000000, 0x8000000000000000, 0x7FF0000000000000, 0xFFF0000000000000,
                0x0000000000000001, 0x000FFFFFFFFFFFFF, 0x8000000000000001, 0x0010000000000000,
                0xBFF0000000000000, 0x3FF0000000000000, 0x7FEFFFFFFFFFFFFF, 0x4000000000000000,
                0x3CB0000000000000, 0xC010000000000000, 0x0008000000000000, 0x3FE0000000000000]
    vals = specials + [rng.getrandbits(64) for _ in range(44)]
    rng.shuffle(vals)
    raw = "".join(f"\\{b:02x}" for v in vals for b in _st.pack("<Q", v))
    other = vals[::-1]
    raw2 = "".join(f"\\{b:02x}" for v in other for b in _st.pack("<Q", v))
    def loop(name, body):
        # A byte offset k steps by 8 up to 8n, as compilers emit it.
        return f"""(func (export "{name}") (param $o i32) (param $a i32) (param $b i32) (param $n i32) (local $x i32) (local $lim i32)
          (block $out
            (br_if $out (i32.le_s (local.get $n) (i32.const 0)))
            (local.set $lim (i32.shl (local.get $n) (i32.const 3)))
            (loop $top
              (f64.store (i32.add (local.get $o) (local.get $x)) {body})
              (local.set $x (i32.add (local.get $x) (i32.const 8)))
              (br_if $top (i32.ne (local.get $x) (local.get $lim))))))"""
    A = "(f64.load (i32.add (local.get $a) (local.get $x)))"
    B = "(f64.load (i32.add (local.get $b) (local.get $x)))"
    funcs = [loop("f_sqrt", f"(f64.sqrt {A})"), loop("f_div", f"(f64.div {A} {B})"),
             loop("f_sqrt_div", f"(f64.div (f64.sqrt {A}) {B})"), loop("f_mul_add", f"(f64.add (f64.mul {A} {B}) {A})"),
             loop("f_div_sqrt", f"(f64.sqrt (f64.div {A} {B}))")]
    calls = []
    for name in ("f_sqrt", "f_div", "f_sqrt_div", "f_mul_add", "f_div_sqrt"):
        for a, b in ((4096, 8192), (4100, 8192), (4096, 4096), (4104, 8200)):
            for o in (12288, a, a + 8, a - 8, b, b + 8, 12292):
                for n in (0, 1, 2, 3, 4, 5, 7, 8, 9, 16, 17, 31, 32, 33, 63, 64):
                    calls.append((name, [o, a, b, n], None))
    mod = f"""(module (memory 1) (data (i32.const 4096) "{raw}") (data (i32.const 8192) "{raw2}") {" ".join(funcs)})"""
    return mod, calls


def adv_vec_ext():
    """Track T5 (src/ir_vec_ext.clvr). SIMD128 crypto: rotl64(a ^ b, n) for every n (XAR), rotations by
    half the lane (REV32 / REV64), xor3 and bcax in every operand position under register pressure
    (VPTERNLOGD), producers with a second user. Promoted cells: ChaCha-like quarter rounds on
    constant addresses, exits through br_table and to traps, f32 / f64 NaN payload cells, nested
    loops, cells past the minimum memory, loops that also touch other memory (not promoted).
    Byte scans that start at every offset 0..66 and end at every lane of the first blocks, and that
    run into the end of the 64 KiB page. Strict IEEE lanes of adjacent f32 / f64 stores (no FMA)."""
    import struct as _st
    rng = random.Random(0x7E5)
    funcs, calls = [], []
    # --- SIMD128 crypto ---------------------------------------------------------------
    a, b, c, e = ["local.get 0 v128.load offset=" + str(16 * i) for i in range(4)]
    for n in range(1, 64):
        name = f"xar_{n}"
        funcs.append(f"""(func (export "{name}") (param i32) (local v128)
            i32.const 1024 {a} {b} v128.xor local.tee 1 i32.const {n} i64x2.shl local.get 1 i32.const {64 - n} i64x2.shr_u v128.or v128.store)""")
        calls.extend((name, [p], None) for p in (0, 3, 16, 65488, 65500))
    for n in (8, 16, 24, 7):
        name = f"rot32_{n}"
        funcs.append(f"""(func (export "{name}") (param i32) (local v128)
            i32.const 1024 {a} local.tee 1 i32.const {n} i32x4.shl local.get 1 i32.const {32 - n} i32x4.shr_u v128.or v128.store)""")
        calls.extend((name, [p], None) for p in (0, 5, 48))
    for n in (32, 31, 33):
        name = f"rot64_{n}"
        funcs.append(f"""(func (export "{name}") (param i32) (local v128)
            i32.const 1024 {a} local.tee 1 i32.const {n} i64x2.shl local.get 1 i32.const {64 - n} i64x2.shr_u v128.or v128.store)""")
        calls.extend((name, [p], None) for p in (0, 5, 48))
    # the xor has a second user: no XAR
    funcs.append(f"""(func (export "xar_shared") (param i32) (local v128)
        i32.const 1024 {a} {b} v128.xor local.tee 1 i32.const 14 i64x2.shl local.get 1 i32.const 50 i64x2.shr_u v128.or v128.store
        i32.const 1040 local.get 1 v128.store)""")
    calls.extend(("xar_shared", [p], None) for p in (0, 9, 32))
    # xor3 / bcax with every operand order, and with three more live vectors so the destination
    # register can be any operand or none of them
    for sn, (inner_op, outer_op) in {"x3": ("v128.xor", "v128.xor"), "bc": ("v128.andnot", "v128.xor")}.items():
        for k, (x, y, z) in enumerate(((a, b, c), (b, c, a), (c, a, b), (a, a, b), (b, a, a))):
            for side in (0, 1):
                name = f"tern_{sn}_{k}_{side}"
                inner = f"{y} {z} {inner_op}"
                body = f"{inner} {x}" if side else f"{x} {inner}"
                funcs.append(f"""(func (export "{name}") (param i32) (local v128 v128 v128)
                    {a} local.set 1 {b} local.set 2 {c} local.set 3
                    i32.const 1024 {body} {outer_op} v128.store
                    i32.const 1040 local.get 1 local.get 2 v128.xor local.get 3 v128.xor v128.store)""")
                calls.extend((name, [p], None) for p in (0, 1, 17, 65488))
        for k, (x, y, z) in enumerate(((1, 2, 3), (2, 3, 1), (3, 1, 2), (1, 1, 2))):
            name = f"tern_{sn}_live_{k}"
            funcs.append(f"""(func (export "{name}") (param i32) (local v128 v128 v128)
                {a} local.set 1 {b} local.set 2 {c} local.set 3
                i32.const 1024 local.get {x} local.get {y} local.get {z} {inner_op} {outer_op} v128.store
                i32.const 1040 local.get 3 v128.store i32.const 1056 local.get 2 v128.store
                i32.const 1072 local.get 1 v128.store)""")
            calls.extend((name, [p], None) for p in (0, 2, 40))
    # Keccak-like chi row a ^ (~b & c) on five lanes, then theta and rho steps
    funcs.append(f"""(func (export "keccak_row") (param i32) (local v128 v128 v128 v128 v128)
        {a} local.set 1 {b} local.set 2 {c} local.set 3 {e} local.set 4 local.get 0 v128.load offset=64 local.set 5
        i32.const 1024 local.get 1 local.get 3 local.get 2 v128.andnot v128.xor v128.store
        i32.const 1040 local.get 2 local.get 4 local.get 3 v128.andnot v128.xor v128.store
        i32.const 1056 local.get 3 local.get 5 local.get 4 v128.andnot v128.xor v128.store
        i32.const 1072 local.get 4 local.get 1 local.get 5 v128.andnot v128.xor v128.store
        i32.const 1088 local.get 5 local.get 2 local.get 1 v128.andnot v128.xor v128.store
        i32.const 1104 local.get 1 local.get 2 local.get 3 v128.xor v128.xor
          local.get 4 local.get 5 v128.xor local.tee 5 i32.const 1 i64x2.shl local.get 5 i32.const 63 i64x2.shr_u v128.or v128.xor
          local.tee 5 i32.const 44 i64x2.shl local.get 5 i32.const 20 i64x2.shr_u v128.or v128.store)""")
    calls.extend(("keccak_row", [p], None) for p in (0, 7, 33, 65456, 65500))
    # --- promoted cells -----------------------------------------------------------------
    def ld(k): return f"(i32.load (i32.const {64 + 4 * k}))"
    def st(k, v): return f"(i32.store (i32.const {64 + 4 * k}) {v})"
    def qr(x, y, z, w_):
        out = []
        for (p_, q_, r_, n) in ((x, y, w_, 16), (z, w_, y, 12), (x, y, w_, 8), (z, w_, y, 7)):
            out.append(st(p_, f"(i32.add {ld(p_)} {ld(q_)})"))
            out.append(st(r_, f"(i32.rotl (i32.xor {ld(r_)} {ld(p_)}) (i32.const {n}))"))
        return " ".join(out)
    rounds = " ".join(qr(i, 4 + i, 8 + i, 12 + i) for i in range(4)) + " " + \
        " ".join(qr(i, 4 + (i + 1) % 4, 8 + (i + 2) % 4, 12 + (i + 3) % 4) for i in range(4))
    funcs.append(f"""(func (export "cells_chacha") (param $n i32) (result i32) (local $i i32)
        (block $out (loop $top
          (br_if $out (i32.ge_u (local.get $i) (local.get $n)))
          {rounds}
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $top)))
        (i32.xor (i32.load (i32.const 64)) (i32.load (i32.const 124))))""")
    calls.extend(("cells_chacha", [n], None) for n in (0, 1, 2, 3, 10, 37))
    # exits through br_table (one arm traps), i32 / f32 / f64 / i64 cells with NaN payloads
    funcs.append("""(func (export "cells_exits") (param $n i32) (param $k i32) (result i32) (local $i i32)
        (block $t (block $b (block $a
          (loop $top
            (i32.store (i32.const 200) (i32.add (i32.load (i32.const 200)) (i32.const 3)))
            (f32.store (i32.const 204) (f32.neg (f32.load (i32.const 204))))
            (f64.store (i32.const 208) (f64.abs (f64.load (i32.const 208))))
            (i64.store (i32.const 216) (i64.rotl (i64.load (i32.const 216)) (i64.const 5)))
            (local.set $i (i32.add (local.get $i) (i32.const 1)))
            (br_if $top (i32.lt_u (local.get $i) (local.get $n))))
          (br_table $a $b $t (local.get $k)))
          (return (i32.add (i32.load (i32.const 200)) (i32.load (i32.const 204)))))
        (return (i32.wrap_i64 (i64.add (i64.load (i32.const 216)) (i64.load (i32.const 208))))))
      unreachable)""")
    calls.extend(("cells_exits", [n, k], None) for n in (0, 1, 2, 5, 33) for k in (0, 1, 2, 7))
    # nested loops: the inner loop's cells are promoted; the outer loop also writes other memory
    funcs.append("""(func (export "cells_nested") (param $n i32) (param $p i32) (result i32) (local $i i32) (local $j i32)
        (loop $outer
          (local.set $j (i32.const 0))
          (loop $inner
            (i64.store (i32.const 232) (i64.add (i64.load (i32.const 232)) (i64.load (i32.const 240))))
            (i64.store (i32.const 240) (i64.xor (i64.load (i32.const 240)) (i64.shl (i64.load (i32.const 232)) (i64.const 3))))
            (local.set $j (i32.add (local.get $j) (i32.const 1)))
            (br_if $inner (i32.lt_u (local.get $j) (i32.const 5))))
          (i32.store8 (i32.add (local.get $p) (local.get $i)) (i32.wrap_i64 (i64.load (i32.const 232))))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br_if $outer (i32.lt_u (local.get $i) (local.get $n))))
        (i32.wrap_i64 (i64.load (i32.const 240))))""")
    calls.extend(("cells_nested", [n, p], None) for n in (1, 2, 9) for p in (228, 236, 300, 65535))
    # a dynamic store may hit a cell: not promoted, still exact
    funcs.append("""(func (export "cells_alias") (param $n i32) (param $p i32) (result i32) (local $i i32)
        (loop $top
          (i32.store (i32.const 256) (i32.add (i32.load (i32.const 256)) (i32.const 1)))
          (i32.store (local.get $p) (i32.mul (i32.load (i32.const 256)) (i32.const 7)))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br_if $top (i32.lt_u (local.get $i) (local.get $n))))
        (i32.load (i32.const 256)))""")
    calls.extend(("cells_alias", [n, p], None) for n in (1, 4) for p in (252, 254, 256, 258, 260, 65533))
    # cells at the end of the minimum memory, and one past it (valid only after a grow)
    funcs.append("""(func (export "cells_edge") (param $n i32) (param $g i32) (result i32) (local $i i32)
        (if (local.get $g) (then (drop (memory.grow (i32.const 1)))))
        (loop $top
          (i32.store (i32.const 65532) (i32.add (i32.load (i32.const 65532)) (i32.const 1)))
          (i32.store (i32.const 65536) (i32.add (i32.load (i32.const 65536)) (i32.const 2)))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br_if $top (i32.lt_u (local.get $i) (local.get $n))))
        (i32.load (i32.const 65532)))""")
    calls.extend(("cells_edge", [n, g], None) for n in (1, 3) for g in (0, 1))
    # --- byte scans at every start offset 0..66 ------------------------------------------
    for fn, mark, pred in (("scan_at", 35, "(i32.eq (i32.load8_u (local.get $p)) (i32.const 35))"),
                           ("range_at", 47, "(i32.ge_u (i32.sub (i32.load8_u (local.get $p)) (i32.const 97)) (i32.const 26))")):
        funcs.append(f"""(func (export "{fn}") (param $p i32) (param $end i32) (param $hit i32) (result i32)
            (if (i32.lt_u (local.get $hit) (i32.const 65536)) (then (i32.store8 (local.get $hit) (i32.const {mark}))))
            (block $out
              (br_if $out (i32.ge_u (local.get $p) (local.get $end)))
              (loop $top
                (br_if $out {pred})
                (local.set $p (i32.add (local.get $p) (i32.const 1)))
                (br_if $top (i32.lt_u (local.get $p) (local.get $end)))))
            (if (i32.lt_u (local.get $hit) (i32.const 65536)) (then (i32.store8 (local.get $hit) (i32.const 97))))
            (local.get $p))""")
        for off in range(67):
            p = 2048 + off
            for hit in (p, p + 1, p + 15, p + 16, p + 31, p + 32, p + 33, p + 47, p + 64, p + 66, 1 << 20):
                calls.append((fn, [p, p + 100, hit], None))
            calls.append((fn, [p, p + off, 1 << 20], None))
        for p in range(65536 - 70, 65536, 3):
            for end in (65536, 65537, 65600):
                calls.append((fn, [p, end, 1 << 20], None))
                calls.append((fn, [p, end, 65535], None))
    # --- strict IEEE lanes ---------------------------------------------------------------
    specials64 = [0x7FF8000000000000, 0x7FF0000000000001, 0xFFF8000000000123, 0x0, 0x8000000000000000,
                  0x7FF0000000000000, 0xFFF0000000000000, 0x1, 0x000FFFFFFFFFFFFF, 0x3FF0000000000000,
                  0x7FEFFFFFFFFFFFFF, 0x3CB0000000000000, 0xBFF0000000000001, 0x4340000000000000]
    specials32 = [0x7FC00000, 0x7F800001, 0xFFC00123, 0x0, 0x80000000, 0x7F800000, 0xFF800000, 0x1,
                  0x007FFFFF, 0x3F800000, 0x7F7FFFFF, 0x33800000, 0xBF800001, 0x4B000000]
    v64 = specials64 + [rng.getrandbits(64) for _ in range(18)]
    v32 = specials32 + [rng.getrandbits(32) for _ in range(50)]
    raw64 = "".join(f"\\{x:02x}" for v in v64 for x in _st.pack("<Q", v))
    raw32 = "".join(f"\\{x:02x}" for v in v32 for x in _st.pack("<I", v))
    for ty, width, count in (("f64", 8, 2), ("f32", 4, 4)):
        def A(k): return f"({ty}.load offset={width * k} (local.get $a))"
        def B(k): return f"({ty}.load offset={width * k} (local.get $b))"
        for name, expr in (("muladd", lambda k: f"({ty}.add ({ty}.mul {A(k)} {B(k)}) {A(k)})"),
                           ("subdiv", lambda k: f"({ty}.div ({ty}.sub {A(k)} {B(k)}) {B(k)})"),
                           ("minmax", lambda k: f"({ty}.min ({ty}.max {A(k)} {B(k)}) {A(k)})"),
                           ("neg", lambda k: f"({ty}.mul ({ty}.neg {A(k)}) ({ty}.abs {B(k)}))")):
            stores = " ".join(f"({ty}.store offset={width * k} (local.get $o) {expr(k)})" for k in range(count))
            funcs.append(f"""(func (export "ieee_{ty}_{name}") (param $o i32) (param $a i32) (param $b i32) {stores})""")
            src, n = (4096, len(v64)) if ty == "f64" else (6144, len(v32))
            for k in range(0, n - 4, 3):
                a_ = src + width * k
                b_ = src + width * ((k * 7 + 5) % (n - 4))
                for o in (12288, a_, a_ + width, b_ - width, 65536 - 16, 65536 - 8):
                    calls.append((f"ieee_{ty}_{name}", [o, a_, b_], None))
    # --- tiny counted loops, flattened when they run 2..16 times ------------------------
    forms = [("lt_u", 0, 4, 64), ("lt_u", 0, 4, 68), ("lt_u", 0, 1, 16), ("lt_u", 0, 1, 17), ("lt_s", -8, 1, 8),
             ("lt_s", 0x7FFFFFF8, 1, -0x80000000), ("ne", 0, 4, 64), ("ne", 0xFFFFFFF0, 4, 0), ("ne", 0, 4, 68), ("ne", 3, 2, 9),
             ("le_u", 0, 3, 45), ("le_s", -5, 2, 5), ("gt_u", 64, -4, 0), ("gt_s", 6, -1, -6), ("ge_u", 40, -8, 8),
             ("ge_s", 3, -1, -12), ("eq", 0, 1, 1), ("lt_u", 10, 1, 5), ("lt_u", 0, 0x40000000, 0xC0000000)]
    for k, (cmp, start, step, end) in enumerate(forms):
        name = f"flat_{k}"
        funcs.append(f"""(func (export "{name}") (param $p i32) (param $t i32) (result i32) (local $i i32) (local $h i32)
            (local.set $i (i32.const {start}))
            (loop $top
              (local.set $h (i32.xor (i32.rotl (local.get $h) (i32.const 5)) (i32.load8_u (i32.add (local.get $p) (i32.and (local.get $i) (i32.const 255))))))
              (i32.store8 offset=1024 (i32.and (local.get $i) (i32.const 1023)) (local.get $h))
              (if (i32.eq (local.get $i) (local.get $t)) (then (drop (i32.div_u (local.get $h) (i32.const 0)))))
              (br_if $top (i32.{cmp} (local.tee $i (i32.add (local.get $i) (i32.const {step}))) (i32.const {end}))))
            (i32.add (local.get $h) (local.get $i)))""")
        calls.extend((name, [p, t], None) for p in (0, 7, 65530) for t in (-1, start, start + step, start + 3 * step))
    # calls (direct and indirect) inside a tiny counted loop: their arguments come from the iteration
    funcs.append("""(type $t2 (func (param i32 i32) (result i32)))
      (table 2 funcref) (elem (i32.const 0) $flat_mix $flat_mix2)
      (func $flat_mix (param $a i32) (param $b i32) (result i32) (local $n i32)
        (loop $l
          (local.set $a (i32.add (i32.rotl (local.get $a) (i32.const 3)) (i32.mul (local.get $b) (i32.const 9))))
          (br_if $l (i32.lt_u (local.tee $n (i32.add (local.get $n) (i32.const 1))) (i32.and (local.get $b) (i32.const 3)))))
        (local.get $a))
      (func $flat_mix2 (param $a i32) (param $b i32) (result i32) (local $n i32)
        (loop $l
          (local.set $a (i32.xor (local.get $a) (i32.shl (local.get $b) (local.get $n))))
          (br_if $l (i32.lt_u (local.tee $n (i32.add (local.get $n) (i32.const 1))) (i32.and (local.get $a) (i32.const 3)))))
        (local.get $a))
      (func (export "flat_calls") (param $p i32) (param $k i32) (result i32) (local $i i32) (local $h i32)
        (local.set $i (i32.const 0))
        (loop $top
          (local.set $h (call $flat_mix (local.get $h) (i32.add (local.get $i) (local.get $p))))
          (br_if $top (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (i32.const 6))))
        (local.get $h))
      (func (export "flat_calls_ind") (param $p i32) (param $k i32) (result i32) (local $i i32) (local $h i32)
        (local.set $i (i32.const 0))
        (loop $top
          (local.set $h (call_indirect (type $t2) (local.get $h) (i32.add (local.get $i) (local.get $p)) (i32.and (local.get $k) (i32.const 1))))
          (br_if $top (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (i32.const 6))))
        (local.get $h))""")
    calls.extend(("flat_calls_ind", [p, k], None) for p in (0, 3, 1 << 30) for k in (0, 1, 2))
    calls.extend(("flat_calls", [p, k], None) for p in (0, 3, 1 << 30) for k in (0, 1))
    # the test reads the counter through a later local.get; the counter is read after its update
    funcs.append("""(func (export "flat_reread") (param $p i32) (result i32) (local $i i32) (local $s i32)
        (local.set $i (i32.const 0))
        (loop $top
          (local.set $s (i32.add (local.get $s) (i32.load offset=64 (i32.shl (local.get $i) (i32.const 2)))))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (i32.store offset=2048 (i32.shl (local.get $i) (i32.const 2)) (i32.add (local.get $s) (local.get $p)))
          (br_if $top (i32.lt_u (local.get $i) (i32.const 12))))
        (local.get $s))""")
    calls.extend(("flat_reread", [p], None) for p in (0, 5, 1 << 31))
    # the chacha20 block shape: copy, rounds on cells, feed-forward
    funcs.append(f"""(func (export "flat_chacha") (param $blocks i32) (result i32) (local $b i32) (local $r i32) (local $i i32) (local $h i32)
        (loop $next
          (i32.store (i32.const 48) (i32.add (local.get $b) (i32.const 1)))
          (local.set $i (i32.const 0))
          (loop $copy
            (i32.store offset=128 (local.get $i) (i32.load (local.get $i)))
            (br_if $copy (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 4))) (i32.const 64))))
          (local.set $r (i32.const 0))
          (loop $double
            {rounds.replace("(i32.const 6", "(i32.const 19").replace("(i32.const 7", "(i32.const 20").replace("(i32.const 8", "(i32.const 21").replace("(i32.const 9", "(i32.const 22").replace("(i32.const 10", "(i32.const 23").replace("(i32.const 11", "(i32.const 24").replace("(i32.const 12", "(i32.const 25")}
            (br_if $double (i32.lt_u (local.tee $r (i32.add (local.get $r) (i32.const 1))) (i32.const 3))))
          (local.set $i (i32.const 0))
          (loop $out
            (local.set $h (i32.xor (i32.rotl (local.get $h) (i32.const 5))
              (i32.add (i32.load (local.get $i)) (i32.load offset=128 (local.get $i)))))
            (br_if $out (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 4))) (i32.const 64))))
          (br_if $next (i32.lt_u (local.tee $b (i32.add (local.get $b) (i32.const 1))) (local.get $blocks))))
        (local.get $h))""")
    calls.extend(("flat_chacha", [n], None) for n in (1, 2, 5))
    head = "".join(f"\\{(i * 37 + 11) & 255:02x}" for i in range(192))
    mod = f"""(module (memory 1) (data (i32.const 0) "{head}")
      (data (i32.const 2048) "{'a' * 3000}") (data (i32.const 62000) "{'b' * 3536}")
      (data (i32.const 4096) "{raw64}") (data (i32.const 6144) "{raw32}") {" ".join(funcs)})"""
    return mod, calls

def adv_arm64_sched():
    """Branch layout and flags (src/ir_arm64_sched.clvr): loops whose latch carries copies that stay
    live at the exit (latch first), CBZ / TBZ / i64 latches, exits with copies on both edges,
    non-encodable constants in leaf loops, compares that branch on their flags while their 0/1
    value has other uses, and f32 / f64 and/or chains (FCCMP) over NaN, +-0, +-inf and subnormals."""
    rng = random.Random(0xA64)
    F64 = [0x7FF8000000000000, 0xFFF8000000000001, 0x7FF0000000000001, 0x0000000000000000, 0x8000000000000000,
           0x7FF0000000000000, 0xFFF0000000000000, 0x0000000000000001, 0x8000000000000001, 0x3FF0000000000000,
           0xBFF0000000000000, 0x4000000000000000, 0x3FF0000000000001, 0x7FEFFFFFFFFFFFFF]
    F32 = [0x7FC00000, 0xFFC00001, 0x7F800001, 0x00000000, 0x80000000, 0x7F800000, 0xFF800000, 0x00000001,
           0x3F800000, 0xBF800000, 0x40000000, 0x3F800001]
    funcs = []
    # Swap / rotate loops: the copies of the latch stay live at the exit.
    funcs.append("""(func (export "fib") (param $n i32) (param $a i32) (param $b i32) (result i32) (local $t i32) (local $i i32)
      (loop $l (local.set $t (i32.add (local.get $a) (local.get $b))) (local.set $a (local.get $b)) (local.set $b (local.get $t))
        (local.set $i (i32.add (local.get $i) (i32.const 1))) (br_if $l (i32.lt_u (local.get $i) (local.get $n))))
      (i32.add (i32.mul (local.get $a) (i32.const 31)) (local.get $b)))""")
    funcs.append("""(func (export "rot") (param $n i32) (param $a i32) (param $b i32) (result i32) (local $c i32) (local $d i32)
      (local.set $c (i32.const 7)) (local.set $d (i32.const 9))
      (block $out (br_if $out (i32.eqz (local.get $n)))
        (loop $l (local.set $d (local.get $c)) (local.set $c (local.get $b)) (local.set $b (local.get $a))
          (local.set $a (i32.xor (i32.rotl (local.get $d) (i32.const 5)) (local.get $c)))
          (local.set $n (i32.sub (local.get $n) (i32.const 1))) (br_if $l (local.get $n))))
      (i32.xor (i32.xor (local.get $a) (i32.shl (local.get $b) (i32.const 8))) (i32.xor (i32.shl (local.get $c) (i32.const 16)) (local.get $d))))""")
    # TBZ / TBNZ, CBZ on i64 and eqz latches.
    funcs.append("""(func (export "tbz") (param $n i32) (param $a i32) (param $b i32) (result i32) (local $s i32)
      (loop $l (local.set $s (i32.add (local.get $s) (local.get $a))) (local.set $a (local.get $b))
        (local.set $b (i32.shr_u (local.get $n) (i32.const 1))) (local.set $n (i32.add (local.get $n) (i32.const 3)))
        (br_if $l (i32.eqz (i32.and (local.get $n) (i32.const 16)))))
      (i32.add (local.get $s) (i32.mul (local.get $a) (local.get $b))))""")
    funcs.append("""(func (export "cbz64") (param $n i32) (param $a i32) (param $b i32) (result i64) (local $x i64) (local $y i64) (local $k i64)
      (local.set $k (i64.extend_i32_u (i32.and (local.get $n) (i32.const 63))))
      (local.set $x (i64.extend_i32_s (local.get $a))) (local.set $y (i64.extend_i32_u (local.get $b)))
      (block $out (br_if $out (i64.eqz (local.get $k)))
        (loop $l (local.set $x (i64.add (local.get $y) (i64.shl (local.get $x) (i64.const 1)))) (local.set $y (i64.sub (local.get $x) (local.get $y)))
          (local.set $k (i64.sub (local.get $k) (i64.const 1))) (br_if $l (i64.ne (local.get $k) (i64.const 0)))))
      (i64.xor (local.get $x) (i64.rotl (local.get $y) (i64.const 17))))""")
    # Early exit with copies on both edges, value live on each.
    funcs.append("""(func (export "both") (param $n i32) (param $a i32) (param $b i32) (result i32) (local $i i32) (local $r i32) (local $p i32)
      (local.set $r (i32.const -1))
      (block $out
        (loop $l
          (if (i32.gt_u (i32.and (i32.mul (local.get $a) (i32.const 2654435761)) (i32.const 1023)) (local.get $b))
            (then (local.set $r (local.get $p)) (local.set $p (local.get $a)) (br $out)))
          (local.set $p (local.get $a)) (local.set $a (i32.add (i32.rotl (local.get $a) (i32.const 3)) (local.get $i)))
          (local.set $i (i32.add (local.get $i) (i32.const 1))) (br_if $l (i32.lt_s (local.get $i) (local.get $n)))))
      (i32.add (i32.add (local.get $r) (i32.mul (local.get $p) (i32.const 3))) (i32.mul (local.get $i) (i32.const 7))))""")
    # Non-encodable constants in a leaf loop: CMP, ADD/SUB and logical immediates.
    funcs.append("""(func (export "consts") (param $n i32) (param $a i32) (param $b i32) (result i32) (local $i i32) (local $s i32)
      (block $out (br_if $out (i32.le_s (local.get $n) (i32.const 0)))
        (loop $l
          (local.set $s (i32.add (local.get $s) (select (i32.xor (local.get $a) (i32.const 0x12345))
            (i32.and (local.get $b) (i32.const 0x5A5A1234)) (i32.lt_u (local.get $a) (i32.const 62192)))))
          (local.set $s (i32.sub (local.get $s) (i32.const 0x87654)))
          (local.set $a (i32.add (i32.mul (local.get $a) (i32.const 1103515245)) (i32.const 12345)))
          (local.set $b (i32.or (i32.shr_u (local.get $b) (i32.const 1)) (i32.const 0x40001)))
          (local.set $i (i32.add (local.get $i) (i32.const 1))) (br_if $l (i32.ne (local.get $i) (local.get $n)))))
      (local.get $s))""")
    # A compare whose 0/1 value has other uses (the next iteration and the exit) decides the
    # branch that ends its block on its flags.
    # The branch tests the 0/1 value directly, through eqz, through a compare with zero, or through
    # an AND with 1 (TBZ/TBNZ #0) or with another bit (never set).
    tests = {"v": "(local.get $c)", "eqz": "(i32.eqz (local.get $c))", "ne0": "(i32.ne (local.get $c) (i32.const 0))",
             "eq0": "(i32.eq (local.get $c) (i32.const 0))", "and1": "(i32.and (local.get $c) (i32.const 1))",
             "and2": "(i32.and (local.get $c) (i32.const 2))", "lts": "(i32.lt_s (local.get $c) (i32.const 0))"}
    flags = []
    for name, cmp in (("flag_lt", "(i32.lt_s (local.get $a) (local.get $b))"),
                      ("flag_eqz", "(i32.eqz (i32.and (local.get $a) (i32.const 6)))"),
                      ("flag_geu", "(i32.ge_u (local.get $a) (i32.const 0xFFFF0000))"),
                      ("flag_ne64", "(i64.ne (i64.extend_i32_s (local.get $a)) (i64.extend_i32_u (local.get $b)))"),
                      ("flag_chain", "(i32.and (i32.gt_s (local.get $a) (i32.const 3)) (i32.ne (local.get $b) (local.get $a)))"),
                      ("flag_fchain", "(i32.or (f64.lt (f64.convert_i32_s (local.get $a)) (f64.const 0x1p40)) (f32.ne (f32.reinterpret_i32 (local.get $b)) (f32.reinterpret_i32 (local.get $b))))")):
      for tk, test in tests.items():
        name_t = f"{name}_{tk}"
        flags.append(name_t)
        funcs.append(f"""(func (export "{name_t}") (param $n i32) (param $a i32) (param $b i32) (result i32) (local $c i32) (local $s i32) (local $i i32)
          (block $out (loop $l
            (local.set $s (i32.add (i32.mul (local.get $s) (i32.const 3)) (local.get $c)))
            (local.set $a (i32.add (local.get $a) (i32.const 0x3F1)))
            (local.set $i (i32.add (local.get $i) (i32.const 1)))
            (br_if $out (i32.ge_u (local.get $i) (local.get $n)))
            (local.set $c {cmp})
            (br_if $l {test})))
          (i32.add (i32.mul (local.get $s) (i32.const 7)) (i32.add (local.get $i) (local.get $c))))""")
    # f64 / f32 compare chains in branches, selects and values, mixed with integer leaves.
    fops = ("eq", "ne", "lt", "gt", "le", "ge")
    chains = []
    for k in range(10):
        ty = "f64" if k % 3 != 2 else "f32"
        ops = [rng.choice(fops) for _ in range(3)]
        j1, j2 = rng.choice(("and", "or")), rng.choice(("and", "or"))
        third = rng.choice(("fp", "int", "none"))
        X = [f"(local.get $x{t})" for t in range(4)]
        l1 = f"({ty}.{ops[0]} {X[0]} {X[1]})"
        l2 = f"({ty}.{ops[1]} {X[2]} {X[rng.choice((0, 3))]})"
        e = f"(i32.{j1} {l1} {l2})"
        if third == "fp": e = f"(i32.{j2} {e} ({ty}.{ops[2]} {X[1]} {X[3]}))"
        elif third == "int": e = f"(i32.{j2} ({rng.choice(('i32.lt_s', 'i32.ne', 'i32.ge_u'))} (local.get $m) (i32.const 5)) {e})"
        chains.append((ty, e))
    for k, (ty, e) in enumerate(chains):
        cv = "f64.reinterpret_i64" if ty == "f64" else "f32.reinterpret_i32"
        wrap = (lambda v: f"({cv} (local.get {v}))") if ty == "f64" else (lambda v: f"({cv} (i32.wrap_i64 (local.get {v})))")
        sets = " ".join(f"(local.set $x{t} {wrap('$p' + str(t))})" for t in range(4))
        funcs.append(f"""(func (export "fc_br{k}") (param $p0 i64) (param $p1 i64) (param $p2 i64) (param $p3 i64) (param $m i32) (result i32)
          (local $x0 {ty}) (local $x1 {ty}) (local $x2 {ty}) (local $x3 {ty}) {sets}
          (block $t (br_if $t {e}) (return (i32.const 11))) (i32.const 22))""")
        funcs.append(f"""(func (export "fc_val{k}") (param $p0 i64) (param $p1 i64) (param $p2 i64) (param $p3 i64) (param $m i32) (result i32)
          (local $x0 {ty}) (local $x1 {ty}) (local $x2 {ty}) (local $x3 {ty}) {sets}
          (i32.add (i32.mul {e} (i32.const 5)) (select (i32.const 100) (i32.const 200) {e})))""")
        funcs.append(f"""(func (export "fc_loop{k}") (param $p0 i64) (param $p1 i64) (param $p2 i64) (param $p3 i64) (param $m i32) (result i32)
          (local $x0 {ty}) (local $x1 {ty}) (local $x2 {ty}) (local $x3 {ty}) (local $i i32) {sets}
          (loop $l (local.set $i (i32.add (local.get $i) (i32.const 1)))
            (local.set $x0 ({ty}.add (local.get $x0) ({ty}.const 0.5)))
            (br_if $l (i32.and (i32.lt_u (local.get $i) (i32.const 9)) {e})))
          (local.get $i))""")
    calls = []
    ints = [0, 1, 2, 3, 5, 7, 8, 15, 16, 31, 33, 100, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0xFFFF0000, 62192, 0x12345]
    for name in ["fib", "rot", "tbz", "cbz64", "both", "consts"] + flags:
        for _ in range(40 if not name.startswith("flag") else 16):
            n = rng.choice((0, 1, 2, 3, 4, 7, 17, 64, 100))
            calls.append((name, [n, rng.choice(ints) if rng.random() < 0.5 else rng.getrandbits(32),
                                 rng.choice(ints) if rng.random() < 0.5 else rng.getrandbits(32)], None))
    for k, (ty, e) in enumerate(chains):
        pool = F64 if ty == "f64" else F32
        for _ in range(48):
            ps = [rng.choice(pool) if rng.random() < 0.8 else rng.getrandbits(64 if ty == "f64" else 32) for _ in range(4)]
            if rng.random() < 0.3: ps[2] = ps[0]
            m = rng.choice((0, 4, 5, 6, 0xFFFFFFFF))
            for f in ("fc_br", "fc_val", "fc_loop"):
                calls.append((f"{f}{k}", ps + [m], None))
    mod = f"""(module (memory 1) {" ".join(funcs)})"""
    return mod, calls


def adv_bytevec():
    """Byte scan and compare loops with a NEON prefix (src/ir_bytevec.clvr): every bound form,
    single / multiple / range / table / runtime (atom) byte sets, signed and i64 loads, load offsets,
    base + index addressing, written temporaries, two-stream compares with overlapping streams;
    starts at every alignment, the leaving byte at every lane of the first blocks, scans that run
    into the end of the 64 KiB page (exact trap), across memory.grow, and wrapping pointers."""
    rng = random.Random(0xB17E)
    letters = "".join(chr(97 + rng.randrange(26)) for _ in range(4096))
    noise = "".join(f"\\{rng.randrange(256):02x}" for _ in range(4096))
    tail = "".join(chr(97 + rng.randrange(26)) for _ in range(1024))
    preds = {
        # (predicate on the byte in local $t, load opcode, needs $c)
        "hash": ("(i32.eq (local.get $t) (i32.const 35))", "i32.load8_u", False),
        "two": ("(i32.or (i32.eq (local.get $t) (i32.const 44)) (i32.eq (local.get $t) (i32.const 59)))", "i32.load8_u", False),
        "four": ("(i32.or (i32.or (i32.eq (local.get $t) (i32.const 34)) (i32.eq (local.get $t) (i32.const 92)))"
                 " (i32.or (i32.eq (local.get $t) (i32.const 10)) (i32.eq (local.get $t) (i32.const 0))))", "i32.load8_u", False),
        "nondigit": ("(i32.ge_u (i32.sub (local.get $t) (i32.const 48)) (i32.const 10))", "i32.load8_u", False),
        "high": ("(i32.lt_s (local.get $t) (i32.const 0))", "i32.load8_s", False),
        "ctl": ("(i32.or (i32.lt_u (local.get $t) (i32.const 32)) (i32.or (i32.eq (local.get $t) (i32.const 34)) (i32.eq (local.get $t) (i32.const 92))))",
                "i32.load8_u", False),
        "table": ("(i32.and (i32.shr_u (i32.const 0x2C001A40) (i32.and (local.get $t) (i32.const 31)))"
                  " (i32.ge_u (local.get $t) (i32.const 0x60)))", "i32.load8_u", False),
        "notalnum": ("(i32.eqz (i32.or (i32.lt_u (i32.sub (local.get $t) (i32.const 48)) (i32.const 10))"
                     " (i32.lt_u (i32.sub (i32.or (local.get $t) (i32.const 32)) (i32.const 97)) (i32.const 26))))", "i32.load8_u", False),
        "atom": ("(i32.eq (local.get $t) (local.get $c))", "i32.load8_u", True),
        "atom_s": ("(i32.eq (local.get $t) (local.get $c))", "i32.load8_s", True),
        "atom2": ("(i32.or (i32.eq (local.get $t) (local.get $c)) (i32.eq (local.get $t) (i32.const 10)))", "i32.load8_u", True),
        "natom": ("(i32.and (i32.ne (local.get $t) (local.get $c)) (i32.ne (local.get $t) (i32.const 97)))", "i32.load8_u", True),
    }
    bounds = {"ne": "i32.ne", "ltu": "i32.lt_u", "lts": "i32.lt_s", "leu": "i32.le_u", "les": "i32.le_s"}
    funcs, calls = [], []
    def scan(name, pred, load, bound, offset=0):
        # p moves, end is invariant; the guard mirrors the bound.
        guard = {"ne": "i32.eq", "ltu": "i32.ge_u", "lts": "i32.ge_s", "leu": "i32.gt_u", "les": "i32.gt_s"}[bound]
        funcs.append(f"""(func ${name} (param $p i32) (param $end i32) (param $c i32) (result i32) (local $t i32)
          (block $out
            (br_if $out ({guard} (local.get $p) (local.get $end)))
            (loop $top
              (local.set $t ({load} offset={offset} (local.get $p)))
              (br_if $out {pred})
              (local.set $p (i32.add (local.get $p) (i32.const 1)))
              (br_if $top ({bounds[bound]} (local.get $p) (local.get $end)))))
          (local.get $p))
        (func (export "{name}") (param i32 i32 i32 i32 i32) (result i32)
          (i32.store8 (local.get 2) (local.get 3))
          (call ${name} (local.get 0) (local.get 1) (local.get 4)))""")
    for pn, (pred, load, _) in preds.items():
        for bn in bounds:
            scan(f"bv_{pn}_{bn}", pred, load, bn)
    scan("bv_hash_off", preds["hash"][0], "i32.load8_u", "ltu", offset=7)
    # base + index, index bound; i64 loads; an i32 index that counts to a signed limit.
    funcs.append("""(func $bv_index (param $b i32) (param $n i32) (param $c i32) (result i32) (local $i i32) (local $t i32)
      (block $out
        (br_if $out (i32.ge_s (local.get $i) (local.get $n)))
        (loop $top
          (local.set $t (i32.load8_u offset=3 (i32.add (local.get $b) (local.get $i))))
          (br_if $out (i32.eq (local.get $t) (local.get $c)))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br_if $top (i32.lt_s (local.get $i) (local.get $n)))))
      (local.get $i))
    (func (export "bv_index") (param i32 i32 i32 i32 i32) (result i32)
      (i32.store8 (local.get 2) (local.get 3))
      (call $bv_index (local.get 0) (local.get 1) (local.get 4)))
    (func $bv_i64 (param $p i32) (param $end i32) (param $c i64) (result i32)
      (block $out
        (br_if $out (i32.ge_u (local.get $p) (local.get $end)))
        (loop $top
          (br_if $out (i64.eq (i64.load8_s (local.get $p)) (local.get $c)))
          (local.set $p (i32.add (local.get $p) (i32.const 1)))
          (br_if $top (i32.lt_u (local.get $p) (local.get $end)))))
      (local.get $p))
    (func (export "bv_i64") (param i32 i32 i32 i32 i64) (result i32)
      (i32.store8 (local.get 2) (local.get 3))
      (call $bv_i64 (local.get 0) (local.get 1) (local.get 4)))
    (func $bv_match (param $a i32) (param $b i32) (param $n i32) (result i32) (local $i i32)
      (block $out
        (br_if $out (i32.eqz (local.get $n)))
        (loop $top
          (br_if $out (i32.ne (i32.load8_u (i32.add (local.get $a) (local.get $i)))
                              (i32.load8_u offset=1 (i32.add (local.get $b) (local.get $i)))))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br_if $top (i32.lt_u (local.get $i) (local.get $n)))))
      (local.get $i))
    (func (export "bv_match") (param i32 i32 i32 i32 i32) (result i32)
      (i32.store8 (local.get 3) (i32.xor (i32.load8_u (local.get 3)) (local.get 4)))
      (call $bv_match (local.get 0) (local.get 1) (local.get 2)))
    (func $bv_match_ptr (param $a i32) (param $b i32) (param $end i32) (result i32)
      (block $out
        (br_if $out (i32.ge_u (local.get $a) (local.get $end)))
        (loop $top
          (br_if $out (i32.ne (i32.load8_u (local.get $a)) (i32.load8_u (local.get $b))))
          (local.set $a (i32.add (local.get $a) (i32.const 1)))
          (local.set $b (i32.add (local.get $b) (i32.const 1)))
          (br_if $top (i32.lt_u (local.get $a) (local.get $end)))))
      (i32.add (local.get $a) (i32.mul (local.get $b) (i32.const 3))))
    (func (export "bv_match_ptr") (param i32 i32 i32 i32 i32) (result i32)
      (memory.copy (local.get 1) (local.get 0) (i32.and (i32.sub (local.get 2) (local.get 0)) (i32.const 1023)))
      (i32.store8 (local.get 3) (i32.xor (i32.load8_u (local.get 3)) (local.get 4)))
      (call $bv_match_ptr (local.get 0) (local.get 1) (local.get 2)))
    (func (export "bv_grow") (param i32 i32 i32 i32 i32) (result i32)
      (drop (memory.grow (i32.const 1)))
      (i32.store8 (local.get 2) (local.get 3))
      (call $bv_hash_ltu (local.get 0) (local.get 1) (local.get 4)))""")
    PAGE = 65536
    starts = [1024 + k for k in (0, 1, 2, 3, 7, 8, 15, 16, 17, 31)] + [8192 + k for k in (0, 5, 13)] + \
             [PAGE - 1024 + k for k in (0, 3)]
    lens = [0, 1, 2, 15, 16, 17, 18, 31, 32, 33, 34, 47, 48, 49, 50, 64, 65, 100, 257, 1000, 3000]
    def place(p, n):
        ks = [0, 1, 7, 14, 15, 16, 17, 18, 30, 31, 32, 33, 34, 47, 48, 49, 63, 64, 65, n - 1, n, n + 1]
        return [k for k in ks if 0 <= k <= max(n, 0) + 1]
    delim = {"hash": 35, "two": 59, "four": 92, "nondigit": 120, "high": 0xC3, "ctl": 31, "table": 0x66,
             "notalnum": 45, "atom": 0x7E, "atom_s": 0xF0, "atom2": 0x7E, "natom": 0x41}
    cval = {"atom": 0x7E, "atom_s": M32 - 15, "atom2": 0x7E, "natom": 0x61}
    for pn in preds:
        for bn in bounds:
            name = f"bv_{pn}_{bn}"
            for p in rng.sample(starts, 5):
                for n in rng.sample(lens, 7):
                    end = p + n - (1 if bn in ("leu", "les") else 0)
                    for k in rng.sample(place(p, n), min(4, len(place(p, n)))):
                        at = min(p + k, PAGE - 1)
                        calls.append((name, [p, end & M32, at, delim[pn], cval.get(pn, 0)], None))
            # Runs into the page end (the scalar loop traps on the first byte past it), exact ends,
            # wrapping pointers and empty or reversed ranges.
            for p, end in ((PAGE - 40, PAGE + 40), (PAGE - 17, PAGE), (PAGE - 16, PAGE), (PAGE - 33, PAGE - 1),
                           (PAGE - 300, PAGE + 300), (M32 - 20, 12), (M32 - 3, M32), (500, 400), (PAGE, PAGE + 5)):
                calls.append((name, [p, end, PAGE - 64, 0x41, cval.get(pn, 0)], None))
    # The leaving byte at every lane: after one scalar iteration (n = 30) the first block starts at
    # byte 1, after the long peel (n = 200) at byte 32, so bytes 0..66 cover every lane of the first
    # blocks of both, from an aligned and an unaligned start.
    for pn in ("hash", "table"):
        for bn in bounds:
            for p in (1024, 1031):
                for n in (30, 200):
                    end = p + n - (1 if bn in ("leu", "les") else 0)
                    for k in range(min(n, 67)):
                        calls.append((f"bv_{pn}_{bn}", [p, end, p + k, delim[pn], cval.get(pn, 0)], None))
    for c in (0x7E, 0x61, 0x161, M32, 0):
        for p, n in ((1024, 100), (1031, 3000), (8192, 2000), (PAGE - 200, 300), (100, M32), (2000, (1 << 31) + 5)):
            for k in (0, 15, 16, 40, 200):
                calls.append(("bv_index", [p, n, min(p + k + 3, PAGE - 1), 0x7E, c], None))
    for c in (0x23, (1 << 64) - 61, 0x1_0000_0023, (1 << 64) - 1):
        for p, n in ((1024, 64), (8195, 1000), (PAGE - 50, 100)):
            for k in (0, 1, 16, 33, 900):
                calls.append(("bv_i64", [p, p + n, min(p + k, PAGE - 1), 0xC3, c], None))
    for a, b in ((1024, 1024), (1024, 1025), (1025, 1024), (1024, 1040), (8192, 1024), (1030, 2051), (PAGE - 300, 1024)):
        for n in (0, 1, 15, 16, 17, 18, 32, 33, 48, 100, 400, 1000):
            for d in (0, 1, 15, 16, 17, 31, 40, n - 1, n + 5):
                calls.append(("bv_match", [a, b, n, min(a + max(d, 0), PAGE - 1), 1], None))
    for a, b in ((1024, 1040), (1031, 2050)):
        for n in (30, 200):
            for d in range(min(n, 67)):
                calls.append(("bv_match", [a, b, n, a + d, 1], None))
    for a, b in ((1024, 3000), (1100, 1101), (1101, 1100), (1024, 1024), (8192, 9000), (PAGE - 100, 2000)):
        for n in (0, 1, 16, 17, 18, 33, 64, 200, 900):
            for d in (0, 1, 16, 17, 32, n + 3):
                calls.append(("bv_match_ptr", [a, b, a + n, min(b + d, PAGE - 1), 4], None))
    for p, end, at in ((PAGE - 32, PAGE + 64, PAGE + 40), (PAGE - 32, PAGE + 64, PAGE + 64), (PAGE + 5, 2 * PAGE + 9, 2 * PAGE - 2)):
        calls.append(("bv_grow", [p, end, at, 35, 0], None))
    mod = f"""(module (memory 1 2)
      (data (i32.const 1024) "{letters}") (data (i32.const 8192) "{noise}") (data (i32.const {PAGE - 1024}) "{tail}")
      {" ".join(funcs)})"""
    return mod, calls


def adv_memcopy_lz():
    """Fill and copy loops with a bulk prefix, and inline memory.copy / memory.fill
    (src/ir_memcopy.clvr): Binaryen's memset and memmove lowerings verbatim (runtime direction),
    C memset bodies (four i32 stores, a separate counter), every exit form (ne, lt/le/gt/ge signed
    and unsigned, compare before or after the step, raw br_if), strides 1..16 with i32/i64 stores of
    widths 1..8, memarg offsets up to 2^32-1, ascending and descending LZ match copies at every
    distance 0..32 and beyond, runtime-step copies, page-end traps at 64 KiB boundaries, wrapping
    addresses, memory.grow between calls, and memory.copy / memory.fill at every overlap distance
    -40..40, lengths 0..300 and the exact memory end."""
    rng = random.Random(0x7C0B)
    PAGE = 65536
    noise = "".join(f"\\{rng.randrange(256):02x}" for _ in range(8192))
    funcs = []
    # Binaryen memset / memmove lowerings (shims), exactly as wasm-opt emits them for target-cpu=mvp.
    funcs.append("""(func $memset (param i32 i32 i32)
      (if (i32.gt_u (i32.add (local.get 0) (local.get 2)) (i32.shl (memory.size) (i32.const 16))) (then (unreachable)))
      (loop $l (if (local.get 2) (then
        (i32.store8 (i32.add (local.get 0) (local.tee 2 (i32.sub (local.get 2) (i32.const 1)))) (local.get 1))
        (br $l)))))
    (func $memmove (param i32 i32 i32) (local i32 i32)
      (if (i32.or (i32.lt_u (local.tee 3 (i32.shl (memory.size) (i32.const 16))) (i32.add (local.get 0) (local.get 2)))
                  (i32.gt_u (i32.add (local.get 1) (local.get 2)) (local.get 3))) (then (unreachable)))
      (local.set 4 (if (result i32) (i32.gt_u (local.get 0) (local.get 1))
        (then (local.set 3 (i32.sub (local.get 2) (i32.const 1))) (local.set 2 (i32.const -1)) (i32.const -1))
        (else (local.set 3 (i32.const 0)) (i32.const 1))))
      (loop $l (if (i32.eqz (i32.eq (local.get 2) (local.get 3))) (then
        (i32.store8 (i32.add (local.get 0) (local.get 3)) (i32.load8_u (i32.add (local.get 1) (local.get 3))))
        (local.set 3 (i32.add (local.get 3) (local.get 4)))
        (br $l)))))
    (func (export "shim_set") (param i32 i32 i32) (call $memset (local.get 0) (local.get 1) (local.get 2)))
    (func (export "shim_move") (param i32 i32 i32) (call $memmove (local.get 0) (local.get 1) (local.get 2)))
    (func (export "cset") (param $p i32) (param $v i32) (param $n i32) (local $k i32)
      ;; libc memset body: four i32 stores per 16 bytes and a separate counter (n multiple of 4, > 0)
      (local.set $v (i32.mul (i32.and (local.get $v) (i32.const 255)) (i32.const 0x01010101)))
      (loop $l
        (i32.store (local.get $p) (local.get $v))
        (i32.store offset=12 (local.get $p) (local.get $v))
        (i32.store offset=8 (local.get $p) (local.get $v))
        (i32.store offset=4 (local.get $p) (local.get $v))
        (local.set $p (i32.add (local.get $p) (i32.const 16)))
        (br_if $l (i32.ne (local.tee $k (i32.add (local.get $k) (i32.const 4))) (local.get $n)))))""")
    calls = []
    # Fill loops: every bound form, store width, stride and direction.
    bounds = {"ne": ("i32.ne", "i32.eq"), "ltu": ("i32.lt_u", "i32.ge_u"), "lts": ("i32.lt_s", "i32.ge_s"),
              "leu": ("i32.le_u", "i32.gt_u"), "les": ("i32.le_s", "i32.gt_s"),
              "gtu": ("i32.gt_u", "i32.le_u"), "gts": ("i32.gt_s", "i32.le_s"),
              "geu": ("i32.ge_u", "i32.lt_u"), "ges": ("i32.ge_s", "i32.lt_s")}
    stores = {"s8": ("i32.store8", 1, "i32"), "s16": ("i32.store16", 2, "i32"), "s32": ("i32.store", 4, "i32"),
              "l8": ("i64.store8", 1, "i64"), "l16": ("i64.store16", 2, "i64"), "l32": ("i64.store32", 4, "i64"),
              "l64": ("i64.store", 8, "i64")}
    fills = []
    for sn, (op, wd, ty) in stores.items():
        for reps in (1, 2, 4):
            stride = wd * reps
            for bn, (cont, stop) in bounds.items():
                down = bn[0] == "g"
                step = -stride if down else stride
                name = f"fill_{sn}_{reps}_{bn}"
                st = " ".join(f"({op} offset={3 + k * wd} (local.get $p) (local.get $v))" for k in range(reps))
                funcs.append(f"""(func (export "{name}") (param $p i32) (param $end i32) (param $v {ty})
                  (block $out
                    (br_if $out ({stop} (local.get $p) (local.get $end)))
                    (loop $top
                      {st}
                      (local.set $p (i32.add (local.get $p) (i32.const {step})))
                      (br_if $top ({cont} (local.get $p) (local.get $end))))))""")
                fills.append((name, stride, down, bn, ty))
    # The compare reads the pointer before the step; a raw br_if on a down-counter.
    funcs.append("""(func (export "fill_pre") (param $p i32) (param $last i32) (param $v i32) (local $t i32)
      (loop $top
        (i32.store8 (local.get $p) (local.get $v))
        (local.set $t (local.get $p))
        (local.set $p (i32.add (local.get $p) (i32.const 1)))
        (br_if $top (i32.ne (local.get $t) (local.get $last)))))
    (func (export "fill_raw") (param $p i32) (param $n i32) (param $v i32)
      (loop $top
        (i32.store8 offset=4294967295 (local.get $p) (local.get $v))
        (local.set $p (i32.add (local.get $p) (i32.const 1)))
        (br_if $top (local.tee $n (i32.sub (local.get $n) (i32.const 1))))))
    (func (export "fill_idx") (param $b i32) (param $n i32) (param $v i32) (local $i i32)
      (block $out (br_if $out (i32.eqz (local.get $n)))
        (loop $top
          (i32.store16 offset=1 (i32.add (local.get $b) (local.get $i)) (local.get $v))
          (local.set $i (i32.add (local.get $i) (i32.const 2)))
          (br_if $top (i32.lt_u (local.get $i) (local.get $n))))))
    (func (export "fill_gap") (param $p i32) (param $n i32) (param $v i32)
      ;; stores do not tile the stride: no prefix
      (loop $top
        (i32.store (local.get $p) (local.get $v))
        (i32.store offset=8 (local.get $p) (local.get $v))
        (local.set $p (i32.add (local.get $p) (i32.const 16)))
        (br_if $top (local.tee $n (i32.sub (local.get $n) (i32.const 1))))))""")
    # Copy loops: LZ match copies (dst = src + dist, ascending: the RLE / overlap cases), descending
    # copies, pointer pairs, an index with a load offset, a runtime step.
    funcs.append("""(func (export "lz_up") (param $op i32) (param $dist i32) (param $n i32) (local $i i32)
      (block $out (br_if $out (i32.eqz (local.get $n)))
        (loop $top
          (i32.store8 (i32.add (local.get $op) (local.get $i))
                      (i32.load8_u (i32.sub (i32.add (local.get $op) (local.get $i)) (local.get $dist))))
          (br_if $top (i32.ne (local.tee $i (i32.add (local.get $i) (i32.const 1))) (local.get $n))))))
    (func (export "lz_ptr") (param $op i32) (param $m i32) (param $end i32)
      (block $out (br_if $out (i32.ge_u (local.get $op) (local.get $end)))
        (loop $top
          (i32.store8 (local.get $op) (i32.load8_u (local.get $m)))
          (local.set $m (i32.add (local.get $m) (i32.const 1)))
          (local.set $op (i32.add (local.get $op) (i32.const 1)))
          (br_if $top (i32.lt_u (local.get $op) (local.get $end))))))
    (func (export "copy_down") (param $d i32) (param $s i32) (param $n i32)
      (block $out (br_if $out (i32.eqz (local.get $n)))
        (loop $top
          (local.set $n (i32.sub (local.get $n) (i32.const 1)))
          (i32.store8 offset=2 (i32.add (local.get $d) (local.get $n))
                      (i32.load8_s offset=1 (i32.add (local.get $s) (local.get $n))))
          (br_if $top (i32.gt_s (local.get $n) (i32.const 0))))))
    (func (export "copy_i64") (param $d i32) (param $s i32) (param $n i32) (local $i i32)
      (block $out (br_if $out (i32.le_s (local.get $n) (i32.const 0)))
        (loop $top
          (i64.store8 (i32.add (local.get $d) (local.get $i)) (i64.load8_u (i32.add (local.get $s) (local.get $i))))
          (br_if $top (i32.lt_s (local.tee $i (i32.add (local.get $i) (i32.const 1))) (local.get $n))))))
    (func (export "copy_rt") (param $d i32) (param $s i32) (param $i i32) (param $e i32) (param $r i32)
      (block $out (br_if $out (i32.eq (local.get $i) (local.get $e)))
        (loop $top
          (i32.store8 (i32.add (local.get $d) (local.get $i)) (i32.load8_u (i32.add (local.get $s) (local.get $i))))
          (br_if $top (i32.ne (local.tee $i (i32.add (local.get $i) (local.get $r))) (local.get $e))))))
    (func (export "bulk_copy") (param i32 i32 i32) (memory.copy (local.get 0) (local.get 1) (local.get 2)))
    (func (export "bulk_fill") (param i32 i32 i32) (memory.fill (local.get 0) (local.get 1) (local.get 2)))
    (func (export "grow") (param i32) (result i32) (memory.grow (local.get 0)))""")
    bases = [4096, 4097, 4099, 4103, 4111, 12000, PAGE - 600, PAGE - 70]
    lens = [0, 1, 2, 3, 4, 5, 7, 8, 15, 16, 17, 31, 32, 33, 63, 64, 65, 100, 127, 128, 129, 255, 300, 1000, 4100, 5000]
    vals = {"i32": [0, 0xAB, 0xFFFFFFFF, 0x12345678], "i64": [0, 0xFF, (1 << 64) - 1, 0x0123456789ABCDEF]}
    for name, stride, down, bn, ty in fills:
        for n in rng.sample(lens, 9):
            p = rng.choice(bases)
            v = rng.choice(vals[ty])
            if down:
                start, end = p + (n - 1) * stride, p - stride
                if bn in ("geu", "ges"):
                    end = p
            else:
                start, end = p, p + n * stride
                if bn in ("leu", "les"):
                    end = p + (n - 1) * stride
            calls.append((name, [start & M32, end & M32, v], None))
        # Into the page end (exact trap), wrapping pointers and inverted ranges.
        for start, end in ((PAGE - 2 * stride, PAGE + 4 * stride), (PAGE - 64 * stride, PAGE + 64 * stride),
                           (M32 - 3 * stride + 1, 40), (100, 50), (PAGE - 16, PAGE - 16)):
            if down:
                start, end = end, start
            calls.append((name, [start & M32, end & M32, vals[ty][1]], None))
    for p, n in ((4096, 0), (4096, 1), (4097, 100), (PAGE - 50, 49), (PAGE - 50, 50), (PAGE - 50, 51), (PAGE - 4096, 4096), (0, 3)):
        for v in (0, 0x5A, 0x1FF):
            calls.append(("shim_set", [p, v, n], None))
    for p, n in ((4096, 4), (4100, 64), (4100, 1000), (PAGE - 64, 64), (PAGE - 64, 68), (PAGE - 4096, 4096)):
        calls.append(("cset", [p, 0xC3, n], None))
    for p, last in ((4096, 4096), (4096, 4200), (PAGE - 10, PAGE - 1), (PAGE - 10, PAGE), (PAGE - 10, PAGE + 20)):
        calls.append(("fill_pre", [p, last, 0x77], None))
    for p, n in ((4097, 1), (4097, 5), (4097, 300), (PAGE - 100, 99), (PAGE - 100, 100), (PAGE - 100, 101)):
        calls.append(("fill_raw", [(p + 1) & M32, n, 0x31], None))  # offset 2^32-1 + p + 1 wraps past 2^32: traps unless n is tiny
        calls.append(("fill_raw", [0, n, 0x31], None))
    for b, n in ((4096, 2), (4097, 64), (4099, 333), (PAGE - 300, 298), (PAGE - 300, 300)):
        calls.append(("fill_idx", [b, n, 0x1234], None))
    for p, n in ((4096, 1), (4100, 30), (PAGE - 160, 10), (PAGE - 160, 11)):
        calls.append(("fill_gap", [p, n, 0xDEADBEEF], None))
    # LZ copies at every distance, every length class, near and across the page end.
    for dist in list(range(0, 33)) + [40, 47, 48, 63, 64, 65, 100, 1000]:
        for n in (1, 2, 3, 4, 5, 15, 16, 17, 18, 31, 32, 33, 47, 48, 49, 64, 100, 257, 1031):
            op = rng.choice([5000, 5001, 5003, 5007, 6015])
            calls.append(("lz_up", [op, dist, n], None))
            calls.append(("lz_ptr", [op, (op - dist) & M32, op + n], None))
        for n in (16, 40, 300):
            calls.append(("lz_up", [PAGE - n + 1, dist, n], None))
            calls.append(("lz_up", [PAGE - n, dist, n], None))
            calls.append(("lz_ptr", [PAGE - n + 3, PAGE - n + 3 - dist, PAGE + 3], None))
        calls.append(("lz_up", [dist + 2, (dist + 7) & M32, 40], None))   # match before address 0: wraps and traps
    for dist in range(-34, 35):
        for n in (1, 5, 16, 17, 33, 64, 100, 300, 2000):
            d = 20000
            calls.append(("copy_down", [d, (d + dist) & M32, n], None))
            calls.append(("copy_i64", [d, (d + dist) & M32, n], None))
            calls.append(("shim_move", [d, (d + dist) & M32, n], None))
            for i, e, r in ((0, n, 1), (n - 1, -1, -1), (0, n, 2), (n, 0, M32)):
                calls.append(("copy_rt", [d, (d + dist) & M32, i & M32, e & M32, r], None))
        for n in (40, 300):
            calls.append(("shim_move", [PAGE - n, (PAGE - n + dist) & M32, n], None))
            calls.append(("copy_down", [PAGE - n - 2, (PAGE - n - 1 + dist) & M32, n], None))
            calls.append(("copy_down", [PAGE - n - 1, (PAGE - n - 1 + dist) & M32, n], None))
    for dist in range(-40, 41):
        for n in (0, 1, 2, 3, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65, 100, 129, 300):
            calls.append(("bulk_copy", [30000, (30000 + dist) & M32, n], None))
        calls.append(("bulk_copy", [PAGE - 64, (PAGE - 64 + dist) & M32, 64], None))
    for n in (0, 1, 2, 3, 4, 7, 8, 15, 16, 17, 31, 32, 33, 63, 64, 65, 127, 128, 129, 300, 5000):
        for p in (30001, 30016, PAGE - n, PAGE - n + 1):
            calls.append(("bulk_fill", [p & M32, 0x1A5, n], None))
            calls.append(("bulk_copy", [p & M32, 4000, n], None))
            calls.append(("bulk_copy", [4000, p & M32, n], None))
    for d, s_, n in ((PAGE, 0, 0), (PAGE + 1, 0, 0), (0, PAGE, 0), (0, PAGE + 1, 0), (M32, 0, 2), (0, M32, 2), (M32, M32, 1)):
        calls.append(("bulk_copy", [d, s_, n], None))
        calls.append(("bulk_fill", [d, 7, n], None))
    calls.append(("grow", [1], None))
    for n in (64, 300, 5000):
        calls.append(("bulk_fill", [PAGE - 7, 0x42, n], None))
        calls.append(("bulk_copy", [2 * PAGE - n, PAGE - 100, n], None))
        calls.append(("shim_set", [PAGE - 9, 0x24, n], None))
        calls.append(("fill_s32_4_ltu", [PAGE - 32, PAGE + n, 0x11223344], None))
        calls.append(("lz_up", [PAGE - 5, 3, n], None))
        calls.append(("shim_move", [PAGE - 3, PAGE - 20, n], None))
        calls.append(("bulk_copy", [2 * PAGE - n + 1, 10, n], None))
    mod = f"""(module (memory 1 3)
      (data (i32.const 4096) "{noise}") (data (i32.const {PAGE - 8192}) "{noise}") (data (i32.const 20000) "{noise}")
      {" ".join(funcs)})"""
    return mod, calls


def suite_adversarial(td, jit_test, tally, *, groups=""):
    for name, fn, native in (("memory", adv_memory, True), ("arm_streams", adv_arm_streams, True),
                             ("numeric_params", adv_numeric_params, True), ("arm_control", adv_arm_control, True),
                             ("bigmem", adv_bigmem, True), ("div", adv_div, True),
                             ("control", adv_control, True), ("calls", adv_calls, False),
                             ("upper_bits", adv_upper_bits, False), ("leafregs", adv_leafregs, True),
                             ("ifconv", adv_ifconv, True), ("notfuse", adv_notfuse, True),
                             ("fastpaths", adv_fastpaths, True), ("arm64_abi", adv_arm64_abi, True),
                             ("ir", adv_ir, True), ("ir_edges", adv_ir_edges, True),
                             ("ir_frames", adv_ir_frames, True), ("ir_pressure", adv_ir_pressure, True),
                             ("call_pressure", adv_call_pressure, True), ("pinned", adv_pinned, True), ("cold_holes", adv_cold_holes, True),
                             ("cold_calls", adv_cold_calls, True), ("live_segments", adv_live_segments, True),
                             ("forwarded_results", adv_forwarded_results, True),
                             ("guarded_reloads", adv_guarded_reloads, True),
                             ("sign_extract", adv_sign_extract, True), ("register_bits", adv_register_bits, True),
                             ("bounds_fold", adv_bounds_fold, True), ("byte_swap", adv_byte_swap, True), ("mul_halves", adv_mul_halves, True), ("inline_chains", adv_inline_chains, True),("arm64_fusion", adv_arm64_fusion, True), ("block_merge", adv_block_merge, True), ("bool_thread", adv_bool_thread, True), ("bool_fold", adv_bool_fold, True), ("call_save_recolor", adv_call_save_recolor, True),("eqz_cmp", adv_eqz_cmp, True),
                             ("unique_table", adv_unique_table, True),
                             ("typed_table", adv_typed_table, True), ("changed_table", adv_changed_table, True),
                             ("guarded_dispatch", adv_guarded_dispatch, True), ("mutable_dispatch", adv_mutable_dispatch, True),
                             ("ranges", adv_ranges, True), ("vectors", adv_vectors, True), ("flag_shift", adv_flag_shift, True),
                             ("dsp_tail", adv_dsp_tail, True),
                             ("tail_dup", adv_tail_dup, True), ("dispatch", adv_dispatch, True), ("switch_bits", adv_switch_bits, True),
                             ("exit_arms", adv_exit_arms, True),
                             ("ir_selection", adv_ir_selection, True), ("ir_scaled", adv_ir_scaled, True),
                             ("prefixes", adv_prefixes, True), ("bundles", adv_bundles, True),
                             ("strip_exit", adv_strip_exit, True),
                             ("short_prefix", adv_short_prefix, True), ("affine", adv_affine, True),
                             ("dot_stores", adv_dot_stores, True), ("vector_exit", adv_vector_exit, True),
                             ("index_limits", adv_index_limits, True),
                             ("ir_vectors", adv_ir_vectors, True), ("ir_regions", adv_ir_regions, True),
                             ("wide_params", adv_wide_params, True), ("dynamic_abi", adv_dynamic_abi, True),
                             ("shadow_frame", adv_shadow_frame, True),
                             ("invariant_ranges", adv_invariant_ranges, True),
                             ("wide_import", adv_wide_import, True),
                             ("ir_frame_pressure", adv_ir_frame_pressure, True),
                             ("ir_groups", adv_ir_groups, True), ("ir_nan_bits", adv_ir_nan_bits, True),
                             ("fp_paths", adv_fp_paths, True),
                             ("guarded_recursion", adv_guarded_recursion, True),
                             ("leaf_guard", adv_leaf_guard, True), ("stack_abi", adv_stack_abi, True),
                             ("ir_tail", adv_ir_tail, True), ("ir_memory_edges", adv_ir_memory_edges, True),
                             ("copy_direction", adv_copy_direction, True),
                             ("stride_guards", adv_stride_guards, True),
                             ("ir_loops", adv_ir_loops, True), ("ir_arena", adv_ir_arena, True),
                             ("ir_positions", adv_ir_positions, True),
                             ("ir_partitions", adv_ir_partitions, True),
                             ("passive_data", adv_passive_data, True),
                             ("ir_rebuild", adv_ir_rebuild, True),
                             ("ir_long_edges", adv_ir_long_edges, True),
                             ("frame_restore", adv_frame_restore, True), ("cinc_wrap", adv_cinc_wrap, True),
                             ("const_uses", adv_const_uses, True),
                             ("dispatch_data", adv_dispatch_data, True), ("simd_crypto", adv_simd_crypto, True), ("mul_epu32", adv_mul_epu32, True), ("lane_pressure", adv_lane_pressure, True), ("reload_reach", adv_reload_reach, True),
                             ("unswitch", adv_unswitch, True), ("multi_acc", adv_multi_acc, True),
                             ("host_iv", adv_host_iv, True), ("modular_steps", adv_modular_steps, True), ("host_iv_bounded", adv_host_iv_bounded, True), ("dominating_access", adv_dominating_access, True),
                             ("flag_reuse", adv_flag_reuse, True), ("bytevec", adv_bytevec, True), ("f64_lanes", adv_f64_lanes, True),
                             ("memcopy_lz", adv_memcopy_lz, True), ("vec_ext", adv_vec_ext, True), ("canon_cfg", adv_canon_cfg, True), ("arm64_sched", adv_arm64_sched, True)):
        if groups and name not in groups.split(","):
            continue
        wat, calls = fn()
        p = wat2wasm(wat, td, f"adv_{name}")
        tally.add("adversarial", run_batch(jit_test, p, calls, require_native=native,
                                             global_callback=name in ("pinned", "wide_import")), group=name)
    for name, wat, calls in specialize_host_cases.modules(Gen):
        p = wat2wasm(wat, td, f"adv_specialize_{name}")
        tally.add("adversarial", run_batch(jit_test, p, calls, require_native=True, global_callback=2), group="specialize_host")
    for name, malformed in (("branch_hints", False), ("branch_hints_malformed", True)):
        module, calls = adv_branch_hint_module(malformed)
        p = os.path.join(td, f"adv_{name}.wasm")
        with open(p, "wb") as f:
            f.write(module)
        if groups and name not in groups.split(","):
            continue
        tally.add("adversarial", run_batch(jit_test, p, calls, require_native=True), group=name)


# --------------------------------------------------------------------------------------------
# 3. Operator matrix
# --------------------------------------------------------------------------------------------

BIN = ["add", "sub", "mul", "div_s", "div_u", "rem_s", "rem_u", "and", "or", "xor", "shl", "shr_s", "shr_u",
       "rotl", "rotr"]
CMP = ["eq", "ne", "lt_s", "lt_u", "gt_s", "gt_u", "le_s", "le_u", "ge_s", "ge_u"]
UN32 = [("clz", "i32", "i32"), ("ctz", "i32", "i32"), ("popcnt", "i32", "i32"), ("eqz", "i32", "i32"),
        ("extend8_s", "i32", "i32"), ("extend16_s", "i32", "i32")]
UN64 = [("clz", "i64", "i64"), ("ctz", "i64", "i64"), ("popcnt", "i64", "i64"), ("eqz", "i64", "i32"),
        ("extend8_s", "i64", "i64"), ("extend16_s", "i64", "i64"), ("extend32_s", "i64", "i64")]
CONV = [("i32.wrap_i64", "i64", "i32"), ("i64.extend_i32_s", "i32", "i64"), ("i64.extend_i32_u", "i32", "i64")]

E32 = [0, 1, 2, 31, 32, 33, 0x7FF, 0xFFF, 0x1000, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0xFFFFF000, 0x12345678]
E64 = [0, 1, 2, 63, 64, 65, 0xFFF, 0x1000, 0xFFFFFFFF, 0x100000000, (1 << 63) - 1, 1 << 63, M64, M64 - 4095,
       0x123456789ABCDEF0]
C32 = [0, 1, 4095, 4096, 0x1001, 0xFFF000, -1, -4095, -4096, -4097, 31, 32, 0x7FFFFFFF, -0x80000000]
C64 = [0, 1, 4095, 4096, 0x1001, -1, -4095, -4096, 63, 64, (1 << 63) - 1, -(1 << 63), 0x1234567890]


def suite_matrix(td, jit_test, tally):
    for ty, edges, consts in (("i32", E32, C32), ("i64", E64, C64)):
        mask = M32 if ty == "i32" else M64
        fs, calls = [], []
        pairs = [(a, b) for a in edges for b in edges]
        for op in BIN + CMP:
            rt = "i32" if op in CMP else ty
            fs.append(f'(func (export "{op}") (param {ty} {ty}) (result {rt}) ({ty}.{op} (local.get 0) (local.get 1)))')
            calls += [(op, [a, b], None) for a, b in pairs]
            for c in consts:
                cu = c & mask
                fs.append(f'(func (export "{op}_r{cu:x}") (param {ty}) (result {rt}) ({ty}.{op} (local.get 0) ({ty}.const {c})))')
                fs.append(f'(func (export "{op}_l{cu:x}") (param {ty}) (result {rt}) ({ty}.{op} ({ty}.const {c}) (local.get 0)))')
                calls += [(f"{op}_r{cu:x}", [a], None) for a in edges]
                calls += [(f"{op}_l{cu:x}", [a], None) for a in edges]
            # fused into a local.set / local.tee (destination may also be an operand)
            fs.append(f'(func (export "{op}_set") (param {ty} {ty}) (result {rt}) (local {rt}) (local.set 2 ({ty}.{op} (local.get 0) (local.get 1))) (local.get 2))')
            calls += [(f"{op}_set", [a, b], None) for a, b in pairs[::5]]
            if rt == ty:
                fs.append(f'(func (export "{op}_self") (param {ty} {ty}) (result {ty}) (local.set 0 ({ty}.{op} (local.get 0) (local.get 1))) (local.get 0))')
                fs.append(f'(func (export "{op}_self2") (param {ty} {ty}) (result {ty}) (local.set 1 ({ty}.{op} (local.get 0) (local.get 1))) (i32.const 0) (drop) (local.get 1))')
                fs.append(f'(func (export "{op}_tee") (param {ty} {ty}) (result {ty}) ({ty}.add (local.tee 0 ({ty}.{op} (local.get 0) (local.get 1))) (local.get 0)))')
                calls += [(f"{op}_self", [a, b], None) for a, b in pairs[::5]]
                calls += [(f"{op}_self2", [a, b], None) for a, b in pairs[::7]]
                calls += [(f"{op}_tee", [a, b], None) for a, b in pairs[::7]]
        for op in CMP:
            # compare fused into br_if, if, select, and with immediates
            fs.append(f'''(func (export "{op}_brif") (param {ty} {ty}) (result i32)
              (block $b (br_if $b ({ty}.{op} (local.get 0) (local.get 1))) (return (i32.const 10))) (i32.const 20))''')
            fs.append(f'''(func (export "{op}_if") (param {ty} {ty}) (result i32)
              (if (result i32) ({ty}.{op} (local.get 0) (local.get 1)) (then (i32.const 30)) (else (i32.const 40))))''')
            fs.append(f'''(func (export "{op}_sel") (param {ty} {ty}) (result {ty})
              (select (local.get 0) (local.get 1) ({ty}.{op} (local.get 0) (local.get 1))))''')
            calls += [(f"{op}_{k}", [a, b], None) for k in ("brif", "if", "sel") for a, b in pairs[::3]]
            for c in consts:
                cu = c & mask
                fs.append(f'''(func (export "{op}_brif_c{cu:x}") (param {ty}) (result i32)
                  (block $b (br_if $b ({ty}.{op} (local.get 0) ({ty}.const {c}))) (return (i32.const 10))) (i32.const 20))''')
                fs.append(f'''(func (export "{op}_if_lc{cu:x}") (param {ty}) (result i32)
                  (if (result i32) ({ty}.{op} ({ty}.const {c}) (local.get 0)) (then (i32.const 30)) (else (i32.const 40))))''')
                calls += [(f"{op}_brif_c{cu:x}", [a], None) for a in edges]
                calls += [(f"{op}_if_lc{cu:x}", [a], None) for a in edges]
        uns = UN32 if ty == "i32" else UN64
        for op, it, rt in uns:
            fs.append(f'(func (export "u_{op}") (param {it}) (result {rt}) ({ty}.{op} (local.get 0)))')
            calls += [(f"u_{op}", [a], None) for a in edges]
        fs.append(f'''(func (export "eqz_brif") (param {ty}) (result i32)
          (block $b (br_if $b ({ty}.eqz (local.get 0))) (return (i32.const 1))) (i32.const 2))''')
        fs.append(f'''(func (export "eqz_if") (param {ty}) (result i32)
          (if (result i32) ({ty}.eqz (local.get 0)) (then (i32.const 3)) (else (i32.const 4))))''')
        fs.append(f'''(func (export "nz_brif") (param {ty}) (result i32)
          (block $b (br_if $b ({ty}.ne (local.get 0) ({ty}.const 0))) (return (i32.const 1))) (i32.const 2))''')
        calls += [(f, [a], None) for f in ("eqz_brif", "eqz_if", "nz_brif") for a in edges]
        if ty == "i64":
            for op, it, rt in CONV:
                n = op.replace(".", "_")
                fs.append(f'(func (export "{n}") (param {it}) (result {rt}) ({op} (local.get 0)))')
                calls += [(n, [a], None) for a in (E64 if it == "i64" else E32)]
            fs.append('(func (export "wrap_ext") (param i64) (result i64) (i64.extend_i32_u (i32.wrap_i64 (local.get 0))))')
            fs.append('(func (export "wrap_exts") (param i64) (result i64) (i64.extend_i32_s (i32.add (i32.wrap_i64 (local.get 0)) (i32.const 1))))')
            calls += [(f, [a], None) for f in ("wrap_ext", "wrap_exts") for a in E64]
        # The loader caps a module at 256 exports: split into modules of <= 240 functions.
        import re as _re
        names = [_re.search(r'\(export "([^"]+)"\)', f).group(1) for f in fs]
        for c0 in range(0, len(fs), 240):
            chunk = fs[c0:c0 + 240]
            keep = set(names[c0:c0 + 240])
            cc = [c for c in calls if c[0] in keep]
            p = wat2wasm("(module\n" + "\n".join(chunk) + ")", td, f"matrix_{ty}_{c0 // 240}")
            tally.add("matrix", run_batch(jit_test, p, cc, require_native=True))


# --------------------------------------------------------------------------------------------
# 4. Seeded random programs
# --------------------------------------------------------------------------------------------

class Gen:
    """Random well-typed folded-WAT generator over the integer subset clever-wasm executes."""

    def __init__(self, rnd, nlocals, has_mem, funcs):
        self.r = rnd
        self.locals = nlocals  # list of types
        self.has_mem = has_mem
        self.funcs = funcs     # list of (name, [param types], result type) callable
        self.protected = set()  # loop counters: readable, never written by random code
        self.maxd = rnd.choice([5, 5, 7, 10])  # deeper trees spill the operand stack past x0..x7
        self.budget = 600                        # node budget keeps modules within loader capacity
        self.lbl = 0

    def const(self, ty):
        r = self.r
        pick = r.random()
        if ty == "i32":
            v = r.choice([0, 1, 2, 3, 7, 31, 32, 255, 4095, 4096, 0x7FFFFFFF, -1, -2, -0x80000000, 1 << 16]) if pick < 0.6 \
                else r.randint(-(1 << 31), (1 << 31) - 1)
        else:
            v = r.choice([0, 1, 2, 63, 64, 4095, -1, -4096, (1 << 63) - 1, -(1 << 63), 1 << 32]) if pick < 0.6 \
                else r.randint(-(1 << 63), (1 << 63) - 1)
        return f"({ty}.const {v})"

    def local_of(self, ty, writable=False):
        idx = [i for i, t in enumerate(self.locals) if t == ty and not (writable and i in self.protected)]
        return self.r.choice(idx) if idx else None

    def addr(self, d):
        r = self.r
        if r.random() < 0.99:
            # mostly in-bounds: mask into the first half page (offsets below stay < 4 KiB)
            return f"(i32.and {self.expr('i32', d)} (i32.const {r.choice([0x7FF8, 0x7FFF, 0x3FF, 0x7FFC, 0xFF])}))"
        return self.expr("i32", d)

    def off(self):
        r = self.r
        return r.choice([0, 0, 0, 1, 3, 4, 100, 1000, 4000]) if r.random() < 0.99 else r.choice([32760, 65530, 65536])

    def expr(self, ty, d=0):
        r = self.r
        self.budget -= 1
        if d > self.maxd or self.budget <= 0 or r.random() < 0.18:
            li = self.local_of(ty)
            if li is not None and r.random() < 0.7:
                return f"(local.get {li})"
            return self.const(ty)
        k = r.random()
        if k < 0.40:
            op = r.choice(BIN)
            if op in ("div_s", "div_u", "rem_s", "rem_u") and r.random() < 0.99:
                # mostly non-trapping divisors
                return f"({ty}.{op} {self.expr(ty, d + 1)} ({ty}.or {self.expr(ty, d + 1)} ({ty}.const 1)))"
            return f"({ty}.{op} {self.expr(ty, d + 1)} {self.expr(ty, d + 1)})"
        if k < 0.50:
            st = r.choice(["i32", "i64"])
            op = r.choice(CMP)
            e = f"({st}.{op} {self.expr(st, d + 1)} {self.expr(st, d + 1)})"
            return e if ty == "i32" else f"(i64.extend_i32_u {e})"
        if k < 0.58:
            if ty == "i32":
                return r.choice([f"(i32.{u} {self.expr('i32', d + 1)})" for u in ("clz", "ctz", "popcnt", "eqz", "extend8_s", "extend16_s")]
                                + [f"(i32.wrap_i64 {self.expr('i64', d + 1)})", f"(i64.eqz {self.expr('i64', d + 1)})"])
            return r.choice([f"(i64.{u} {self.expr('i64', d + 1)})" for u in ("clz", "ctz", "popcnt", "extend8_s", "extend16_s", "extend32_s")]
                            + [f"(i64.extend_i32_s {self.expr('i32', d + 1)})", f"(i64.extend_i32_u {self.expr('i32', d + 1)})"])
        if k < 0.64:
            return f"(select {self.expr(ty, d + 1)} {self.expr(ty, d + 1)} {self.expr('i32', d + 1)})"
        if k < 0.70:
            return f"(if (result {ty}) {self.expr('i32', d + 1)} (then {self.expr(ty, d + 1)}) (else {self.expr(ty, d + 1)}))"
        if k < 0.76:
            li = self.local_of(ty, writable=True)
            if li is not None:
                return f"(local.tee {li} {self.expr(ty, d + 1)})"
            return self.const(ty)
        if k < 0.84 and self.has_mem:
            if ty == "i32":
                op = r.choice(["i32.load", "i32.load8_s", "i32.load8_u", "i32.load16_s", "i32.load16_u"])
            else:
                op = r.choice(["i64.load", "i64.load8_s", "i64.load8_u", "i64.load16_s", "i64.load16_u", "i64.load32_s", "i64.load32_u"])
            return f"({op} offset={self.off()} {self.addr(d + 1)})"
        if k < 0.88 and self.funcs:
            cands = [f for f in self.funcs if f[2] == ty]
            if cands:
                name, ps, _ = r.choice(cands)
                return f"(call ${name} {' '.join(self.expr(p, d + 2) for p in ps)})"
        if k < 0.93:
            # block with a value and a conditional early exit
            self.lbl += 1
            lb = f"$b{self.lbl}"
            return (f"(block {lb} (result {ty}) (drop (br_if {lb} {self.expr(ty, d + 1)} {self.expr('i32', d + 1)})) "
                    f"{self.expr(ty, d + 1)})")
        if k < 0.97:
            # br_table selecting among three constants
            self.lbl += 1
            b = f"$t{self.lbl}"
            return (f"(block {b}0 (result {ty}) (block {b}1 (result {ty}) (block {b}2 (result {ty}) "
                    f"{self.expr(ty, d + 1)} {self.expr('i32', d + 1)} (br_table {b}2 {b}1 {b}0)) "
                    f"({ty}.const 3) ({ty}.add) (br {b}0)) ({ty}.const 5) ({ty}.mul))")
        if self.has_mem:
            return f"(i32.add (memory.size) (i32.const 0))" if ty == "i32" else f"(i64.extend_i32_u (memory.size))"
        return self.const(ty)

    def stmt(self, d=0):
        r = self.r
        if d > 3:
            return f"(drop {self.expr(r.choice(['i32', 'i64']), 4)})"
        k = r.random()
        writable = [i for i in range(len(self.locals)) if i not in self.protected]
        if k < 0.45 and writable:
            i = r.choice(writable)
            return f"(local.set {i} {self.expr(self.locals[i], d)})"
        if k < 0.60 and self.has_mem:
            ty = r.choice(["i32", "i64"])
            op = r.choice(["i32.store", "i32.store8", "i32.store16"] if ty == "i32" else
                          ["i64.store", "i64.store8", "i64.store16", "i64.store32"])
            return f"({op} offset={self.off()} {self.addr(d)} {self.expr(ty, d)})"
        if k < 0.75:
            return f"(if {self.expr('i32', d)} (then {self.stmt(d + 1)}) (else {self.stmt(d + 1)}))"
        if k < 0.85 and d < 2:
            # bounded counted loop over a fresh counter local
            i = len(self.locals)
            self.locals.append("i32")
            self.protected.add(i)
            self.lbl += 1
            n = r.choice([1, 2, 3, 7, 16])
            body = " ".join(self.stmt(d + 1) for _ in range(r.randint(1, 3)))
            return (f"(local.set {i} (i32.const 0)) (block $x{self.lbl} (loop $l{self.lbl} "
                    f"(br_if $x{self.lbl} (i32.ge_u (local.get {i}) (i32.const {n}))) {body} "
                    f"(local.set {i} (i32.add (local.get {i}) (i32.const 1))) (br $l{self.lbl})))")
        ty = r.choice(["i32", "i64"])
        return f"(drop {self.expr(ty, d)})"


def gen_module(rnd, idx):
    has_mem = rnd.random() < 0.7
    funcs = []
    parts = []
    nh = rnd.randint(0, 3)
    for h in range(nh):
        ps = [rnd.choice(["i32", "i64"]) for _ in range(rnd.randint(0, 4))]
        rt = rnd.choice(["i32", "i64"])
        g = Gen(rnd, list(ps) + [rnd.choice(["i32", "i64"]) for _ in range(rnd.randint(0, 3))], has_mem, list(funcs))
        body = " ".join(g.stmt() for _ in range(rnd.randint(0, 3))) + " " + g.expr(rt)
        extra = g.locals[len(ps):]
        parts.append(f"(func $h{h} {' '.join(f'(param {p})' for p in ps)} (result {rt}) "
                     f"{' '.join(f'(local {t})' for t in extra)} {body})")
        funcs.append((f"h{h}", ps, rt))
    ps = [rnd.choice(["i32", "i64"]) for _ in range(rnd.randint(1, 4))]
    rt = rnd.choice(["i32", "i64"])
    g = Gen(rnd, list(ps) + [rnd.choice(["i32", "i64"]) for _ in range(rnd.choice([rnd.randint(0, 6), rnd.randint(10, 30)]))], has_mem, funcs)
    body = " ".join(g.stmt() for _ in range(rnd.randint(1, 6))) + " " + g.expr(rt)
    extra = g.locals[len(ps):]
    parts.append(f"(func (export \"main\") {' '.join(f'(param {p})' for p in ps)} (result {rt}) "
                 f"{' '.join(f'(local {t})' for t in extra)} {body})")
    mem = "(memory 1 2) (data (i32.const 0) \"\\01\\23\\45\\67\\89\\ab\\cd\\ef\\fe\\dc\\ba\\98\")" if has_mem else ""
    wat = f"(module {mem}\n" + "\n".join(parts) + ")"
    calls = []
    for _ in range(4):
        args = []
        for p in ps:
            if p == "i32":
                args.append(rnd.choice([0, 1, 7, 0xFFFFFFFF, 0x80000000, rnd.getrandbits(32), rnd.getrandbits(8)]))
            else:
                args.append(rnd.choice([0, 1, M64, 1 << 63, rnd.getrandbits(64), rnd.getrandbits(16)]))
        calls.append(("main", args, None))
    return wat, calls


def suite_fuzz(td, jit_test, tally, n, seed):
    rnd = random.Random(seed)
    for i in range(n):
        wat, calls = gen_module(rnd, i)
        p = wat2wasm(wat, td, f"fuzz_{i}")
        tally.add("fuzz", run_batch(jit_test, p, calls, require_native=True))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--jit-test", default=os.path.join(REPO, "out", "jit_test"))
    ap.add_argument("--fuzz", type=int, default=400)
    ap.add_argument("--seed", type=int, default=20261209)
    ap.add_argument("--json", default="")
    ap.add_argument("--only", default="")
    ap.add_argument("--keep", default="")
    ap.add_argument("--groups", default="", help="adversarial groups to run (comma separated, default all)")
    args = ap.parse_args()
    tally = Tally()
    with tempfile.TemporaryDirectory(prefix="cw-jitdiff-") as td:
        if args.keep:
            td = args.keep
            os.makedirs(td, exist_ok=True)
        suites = [("conformance", lambda: suite_conformance(td, args.jit_test, tally)),
                  ("adversarial", lambda: suite_adversarial(td, args.jit_test, tally, groups=args.groups)),
                  ("matrix", lambda: suite_matrix(td, args.jit_test, tally)),
                  ("fuzz", lambda: suite_fuzz(td, args.jit_test, tally, args.fuzz, args.seed))]
        for name, run in suites:
            if args.only and name not in args.only.split(","):
                continue
            run()
    total = sum(s["calls"] for s in tally.suites.values())
    agree = sum(s["agree"] for s in tally.suites.values())
    print("=== ARM64 JIT vs verified interpreter (bit-exact status/results/memory/globals) ===")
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
