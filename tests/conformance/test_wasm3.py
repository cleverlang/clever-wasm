#!/usr/bin/env python3
"""Wasm 3.0 conformance: wide-arithmetic, custom-page-sizes, branch-hinting, simd128 and relaxed-simd.

Every call runs in the fuel-metered verified interpreter, the native JIT (`out/jit_test --batch`,
ARM64 by default, `--jit-test out/jit_test_x86_64` on x86_64) and, where the module is AOT-capable,
the AOT-to-C output compiled with clang. All three must agree bit-exactly with each other AND with
an independent Python oracle (big-int 128-bit arithmetic, a lane-by-lane SIMD model), so a bug
shared by every engine (e.g. swapped lo/hi halves) still fails.

  python3 tests/conformance/test_wasm3.py [--jit-test PATH] [--fuzz N] [--seed S] [--no-aot]
                                          [--only wide,pages,hints,simd,relaxed] [--json OUT]

Exit status 0 iff there are 0 disagreements.
"""
import argparse
import json
import os
import random
import struct
import subprocess
import sys
import tempfile
from fractions import Fraction

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "../.."))
M64 = (1 << 64) - 1
M32 = (1 << 32) - 1
EDGES64 = [0, 1, 2, 3, 0x7FFF_FFFF, 0x8000_0000, M32, 1 << 32, (1 << 32) + 1,
           0x7FFF_FFFF_FFFF_FFFF, 0x8000_0000_0000_0000, 0x8000_0000_0000_0001, M64 - 1, M64]


def s64(x):
    x &= M64
    return x - (1 << 64) if x >> 63 else x


# ---------------------------------------------------------------------------------------------
# Oracles
# ---------------------------------------------------------------------------------------------

def o_add128(alo, ahi, blo, bhi):
    r = ((ahi << 64 | alo) + (bhi << 64 | blo)) & ((1 << 128) - 1)
    return [r & M64, r >> 64]


def o_sub128(alo, ahi, blo, bhi):
    r = ((ahi << 64 | alo) - (bhi << 64 | blo)) & ((1 << 128) - 1)
    return [r & M64, r >> 64]


def o_mul_wide_u(a, b):
    r = a * b
    return [r & M64, r >> 64]


def o_mul_wide_s(a, b):
    r = (s64(a) * s64(b)) & ((1 << 128) - 1)
    return [r & M64, r >> 64]


# ---------------------------------------------------------------------------------------------
# Engines
# ---------------------------------------------------------------------------------------------

class Tally:
    def __init__(self):
        self.suites = {}
        self.failures = []

    def add(self, suite, ok, detail=""):
        s = self.suites.setdefault(suite, {"calls": 0, "agree": 0})
        s["calls"] += 1
        if ok:
            s["agree"] += 1
        elif len(self.failures) < 40:
            self.failures.append(f"[{suite}] {detail}")


def wat2wasm(wat, td, name):
    src = os.path.join(td, f"{name}.wat")
    out = os.path.join(td, f"{name}.wasm")
    with open(src, "w") as f:
        f.write(wat)
    r = subprocess.run(["wat2wasm", "--enable-all", src, "-o", out], capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"wat2wasm failed on {name}: {r.stderr}\n{wat[:3000]}")
    return out


def run_jit(jit_test, wasm, calls, require_native):
    """calls: [(export, [u64 args])]. Returns [(status, [results], interp_status, [interp], native, match)]."""
    lines = "".join(f"{e} {' '.join(str(a) for a in args)}\n" for e, args in calls)
    cmd = [jit_test, "--batch"] + (["--require-native"] if require_native else []) + [wasm]
    with tempfile.TemporaryFile(mode="w+") as batch:
        batch.write(lines)
        batch.seek(0)
        r = subprocess.run(cmd, stdin=batch, capture_output=True, text=True)
    if r.returncode not in (0, 1):
        raise RuntimeError(f"jit_test failed ({r.returncode}) on {wasm}:\n{r.stdout[-2000:]}\n{r.stderr[-2000:]}")
    out = [l for l in r.stdout.splitlines() if not l.startswith("batch ")]
    if len(out) != len(calls):
        raise RuntimeError(f"jit_test produced {len(out)} lines for {len(calls)} calls on {wasm}:\n{r.stdout[-2000:]}")
    res = []
    for line in out:
        kv = {}
        for tok in line.split()[1:]:
            if "=" in tok:
                k, v = tok.split("=", 1)
                kv[k] = v

        def vals(s):
            return [int(x) for x in s.split(",")] if s else []
        if kv.get("stage") == "load":
            res.append((int(kv.get("status", "-1")), [], int(kv.get("status", "-1")), [], 0, kv.get("match") == "1"))
            continue
        res.append((int(kv.get("status", "-1")), vals(kv.get("res", "")), int(kv.get("interp_status", "-1")),
                    vals(kv.get("interp_res", "")), int(kv.get("native", "0")), kv.get("match") == "1"))
    return res


AOT_EMIT = None


def build_aot_emit(td):
    global AOT_EMIT
    if AOT_EMIT:
        return AOT_EMIT
    exe = os.path.join(td, "w3_aot_emit")
    r = subprocess.run(["clang", "-std=c11", "-O2", "-I" + os.path.join(REPO, "out/jit"),
                        os.path.join(HERE, "w3_aot_emit.c"), os.path.join(REPO, "out/jit/cw_interp.o"), "-lm", "-o", exe],
                       capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"building w3_aot_emit failed:\n{r.stderr}")
    AOT_EMIT = exe
    return exe


def run_aot(td, wasm, name, sigs, calls, mem_bytes=1 << 22):
    """sigs: {export: (nparams, nresults)}. Returns [(trap, [results])] or None if emission is refused."""
    emit = build_aot_emit(td)
    c_path = os.path.join(td, f"aot_{name}.c")
    r = subprocess.run([emit, wasm, c_path], capture_output=True, text=True)
    status = int(r.stdout.split()[0].split("=")[1]) if r.stdout.startswith("status=") else -1
    if status != 0:
        return status
    drv = os.path.join(td, f"aot_drv_{name}.c")
    with open(drv, "w") as f:
        f.write(f'#include <stdio.h>\n#include <stdlib.h>\n#include "{c_path}"\n')
        f.write(f"static uint8_t mem[{mem_bytes}];\n")
        f.write("int main(void){\n  char name[256]; unsigned long long a[16];\n")
        f.write("  while (scanf(\"%255s\", name) == 1) {\n    int n = 0; int ch;\n")
        f.write("    while ((ch = getchar()) != '\\n' && ch != EOF) { if (ch != ' ') { ungetc(ch, stdin); if (scanf(\"%llu\", &a[n]) == 1 && n < 15) n++; } }\n")
        f.write("    memset(mem, 0, sizeof(mem)); memset(cw_mr, 0, sizeof(cw_mr));\n")
        f.write("    cw_ctx_t ctx; memset(&ctx, 0, sizeof(ctx)); ctx.mem = mem; ctx.mem_len = sizeof(mem); ctx.fuel = 1000000000ULL;\n")
        f.write("    cw_init(&ctx); uint64_t r = 0; int nres = 0;\n")
        for exp, (np_, nr) in sigs.items():
            args = "".join(f", a[{k}]" for k in range(np_))
            call = f"r = cw_exp_{exp}(&ctx{args});" if nr > 0 else f"cw_exp_{exp}(&ctx{args});"
            f.write(f'    if (!strcmp(name, "{exp}")) {{ {call} nres = {nr}; }}\n')
        f.write('    printf("trap=%u res=", ctx.trap);\n')
        f.write('    for (int k = 0; k < nres; k++) printf("%s%llu", k ? "," : "", (unsigned long long)(k ? cw_mr[k] : r));\n')
        f.write('    printf("\\n");\n  }\n  return 0;\n}\n')
    exe = os.path.join(td, f"aot_{name}")
    r = subprocess.run(["clang", "-std=c11", "-O2", "-ffp-contract=off", "-w", drv, "-o", exe],
                       capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"clang failed on AOT-C for {name}:\n{r.stderr[-3000:]}")
    lines = "".join(f"{e} {' '.join(str(a) for a in args)}\n" for e, args in calls)
    r = subprocess.run([exe], input=lines, capture_output=True, text=True)
    out = r.stdout.splitlines()
    if len(out) != len(calls):
        raise RuntimeError(f"AOT driver produced {len(out)} lines for {len(calls)} calls on {name}:\n{r.stderr}")
    res = []
    for line in out:
        kv = dict(tok.split("=", 1) for tok in line.split())
        res.append((int(kv["trap"]), [int(x) for x in kv["res"].split(",")] if kv["res"] else []))
    return res


def check_module(tally, suite, td, name, wat, sigs, calls, oracle, args, *, native=True, aot=True, interp_only=False):
    """wat: module text, or the binary itself (bytes). calls: [(export, [args])];
    oracle(export, args) -> (trap_bool, [results]) or None (no oracle)."""
    if isinstance(wat, bytes):
        wasm = os.path.join(td, f"{name}.wasm")
        with open(wasm, "wb") as f:
            f.write(wat)
    else:
        wasm = wat2wasm(wat, td, name)
    jr = run_jit(args.jit_test, wasm, calls, False)
    ar = None
    if aot and not args.no_aot:
        ar = run_aot(td, wasm, name, sigs, calls)
        if isinstance(ar, int):
            tally.add(suite, False, f"{name}: AOT-C emission refused with status {ar}")
            ar = None
    for k, (exp, cargs) in enumerate(calls):
        st, res, ist, ires, nat, match = jr[k]
        detail = f"{name}.{exp}{cargs}: jit=({st},{res}) interp=({ist},{ires}) native={nat}"
        ok = match and st == ist and res == ires
        if native and not nat:
            ok = False
            detail += " [expected native code]"
        if interp_only and nat:
            ok = False
            detail += " [expected interpreter fallback]"
        want = oracle(exp, cargs) if oracle else None
        if want is not None:
            wtrap, wres = want
            if wtrap:
                ok = ok and ist != 0
            else:
                ok = ok and ist == 0 and ires == [x & M64 for x in wres]
            detail += f" oracle=({wtrap},{wres})"
        if ar is not None:
            atrap, ares = ar[k]
            detail += f" aot=({atrap},{ares})"
            ok = ok and ((atrap != 0) == (ist != 0)) and (atrap != 0 or ares == ires)
        tally.add(suite, ok, detail)


# ---------------------------------------------------------------------------------------------
# 1. wide-arithmetic (0xFC 19..22)
# ---------------------------------------------------------------------------------------------

WIDE_DIRECT = """(module
  (func (export "add128") (param i64 i64 i64 i64) (result i64 i64)
    local.get 0 local.get 1 local.get 2 local.get 3 i64.add128)
  (func (export "sub128") (param i64 i64 i64 i64) (result i64 i64)
    local.get 0 local.get 1 local.get 2 local.get 3 i64.sub128)
  (func (export "mul_wide_u") (param i64 i64) (result i64 i64)
    local.get 0 local.get 1 i64.mul_wide_u)
  (func (export "mul_wide_s") (param i64 i64) (result i64 i64)
    local.get 0 local.get 1 i64.mul_wide_s)
  ;; operands from constants, locals and expressions; results consumed by other ops
  (func (export "add128_const") (param i64 i64) (result i64 i64)
    local.get 0 i64.const -1 local.get 1 i64.const 1 i64.add128)
  (func (export "sub128_hi_only") (param i64 i64 i64 i64) (result i64)
    local.get 0 local.get 1 local.get 2 local.get 3 i64.sub128 local.set 0)
  (func (export "mul_lo_only") (param i64 i64) (result i64)
    local.get 0 local.get 1 i64.mul_wide_u drop)
  (func (export "mul_xor") (param i64 i64) (result i64)
    local.get 0 local.get 1 i64.mul_wide_s i64.xor)
  (func (export "mul_sq") (param i64) (result i64 i64)
    local.get 0 local.get 0 i64.mul_wide_u)
  (func (export "add_self") (param i64 i64) (result i64 i64)
    local.get 0 local.get 1 local.get 0 local.get 1 i64.add128)
  (func (export "deep") (param i64 i64 i64 i64) (result i64)
    ;; wide ops under a deep operand stack (positions beyond the register-cached prefix)
    local.get 0 local.get 1 local.get 2 local.get 3
    local.get 0 local.get 1 local.get 2 local.get 3 i64.add128
    local.get 2 local.get 3 i64.mul_wide_u
    i64.sub128 i64.xor i64.add i64.add i64.add i64.add)
)"""


def wide_direct_oracle(exp, a):
    if exp == "add128": return False, o_add128(*a)
    if exp == "sub128": return False, o_sub128(*a)
    if exp == "mul_wide_u": return False, o_mul_wide_u(*a)
    if exp == "mul_wide_s": return False, o_mul_wide_s(*a)
    if exp == "add128_const": return False, o_add128(a[0], M64, a[1], 1)
    if exp == "sub128_hi_only": return False, [o_sub128(*a)[0]]
    if exp == "mul_lo_only": return False, [(a[0] * a[1]) & M64]
    if exp == "mul_xor":
        lo, hi = o_mul_wide_s(*a)
        return False, [lo ^ hi]
    if exp == "mul_sq": return False, o_mul_wide_u(a[0], a[0])
    if exp == "add_self": return False, o_add128(a[0], a[1], a[0], a[1])
    if exp == "deep":
        lo, hi = o_add128(*a)
        mlo, mhi = o_mul_wide_u(a[2], a[3])
        slo, shi = o_sub128(lo, hi, mlo, mhi)
        return False, [((slo ^ shi) + a[3] + a[2] + a[1] + a[0]) & M64]
    return None


# Bignum kernels in the style of libsodium's field arithmetic: loops, memory, carries.
WIDE_BIGNUM = """(module
  (memory 1)
  ;; r[0..8) = a[0..4) * b[0..4)  (schoolbook, 64-bit limbs, mul_wide_u + add128 carry chains)
  (func $mul256 (param $ap i32) (param $bp i32) (param $rp i32)
    (local $i i32) (local $j i32) (local $carry i64) (local $lo i64) (local $hi i64) (local $t i32)
    (local.set $i (i32.const 0))
    (block $done (loop $outer
      (br_if $done (i32.ge_u (local.get $i) (i32.const 4)))
      (local.set $carry (i64.const 0))
      (local.set $j (i32.const 0))
      (block $jd (loop $inner
        (br_if $jd (i32.ge_u (local.get $j) (i32.const 4)))
        (local.set $t (i32.add (local.get $rp) (i32.shl (i32.add (local.get $i) (local.get $j)) (i32.const 3))))
        ;; (lo,hi) = a[i]*b[j] + r[i+j] + carry
        (i64.mul_wide_u
          (i64.load (i32.add (local.get $ap) (i32.shl (local.get $i) (i32.const 3))))
          (i64.load (i32.add (local.get $bp) (i32.shl (local.get $j) (i32.const 3)))))
        (i64.load (local.get $t)) (i64.const 0)
        i64.add128
        (local.get $carry) (i64.const 0)
        i64.add128
        (local.set $hi) (local.set $lo)
        (i64.store (local.get $t) (local.get $lo))
        (local.set $carry (local.get $hi))
        (local.set $j (i32.add (local.get $j) (i32.const 1)))
        (br $inner)))
      (i64.store (i32.add (local.get $rp) (i32.shl (i32.add (local.get $i) (i32.const 4)) (i32.const 3))) (local.get $carry))
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br $outer))))
  (func $seed (param $p i32) (param $x i64) (param $y i64)
    (i64.store (local.get $p) (local.get $x))
    (i64.store offset=8 (local.get $p) (local.get $y))
    (i64.store offset=16 (local.get $p) (i64.xor (local.get $x) (local.get $y)))
    (i64.store offset=24 (local.get $p) (i64.mul (local.get $x) (local.get $y))))
  ;; returns limb k of (seed(x0,y0) * seed(x1,y1)), all limbs are also left in memory
  (func (export "mul256") (param $x0 i64) (param $y0 i64) (param $x1 i64) (param $y1 i64) (result i64)
    (call $seed (i32.const 0) (local.get $x0) (local.get $y0))
    (call $seed (i32.const 32) (local.get $x1) (local.get $y1))
    (call $mul256 (i32.const 0) (i32.const 32) (i32.const 64))
    (i64.xor (i64.xor (i64.load offset=64 (i32.const 0)) (i64.load offset=88 (i32.const 0)))
             (i64.xor (i64.load offset=104 (i32.const 0)) (i64.load offset=120 (i32.const 0)))))
  ;; 256-bit add/sub with borrow propagation through a multi-value block
  (func (export "addsub256") (param $a i64) (param $b i64) (param $c i64) (param $d i64) (result i64 i64)
    (local $lo i64) (local $hi i64)
    (block (result i64 i64)
      (local.get $a) (local.get $b) (local.get $c) (local.get $d) i64.add128)
    (local.set $hi) (local.set $lo)
    (if (result i64 i64) (i64.lt_u (local.get $hi) (local.get $b))
      (then (local.get $lo) (local.get $hi) (local.get $d) (local.get $c) i64.sub128)
      (else (local.get $lo) (local.get $hi) (local.get $c) (local.get $d) i64.mul_wide_s i64.sub128)))
  ;; 128-bit accumulation over a loop: sum_{k<n} (x * (y+k)) as (lo, hi)
  (func (export "acc") (param $x i64) (param $y i64) (param $n i32) (result i64 i64)
    (local $lo i64) (local $hi i64) (local $k i32)
    (block $d (loop $l
      (br_if $d (i32.ge_u (local.get $k) (local.get $n)))
      (local.get $lo) (local.get $hi)
      (i64.mul_wide_u (local.get $x) (i64.add (local.get $y) (i64.extend_i32_u (local.get $k))))
      i64.add128
      (local.set $hi) (local.set $lo)
      (local.set $k (i32.add (local.get $k) (i32.const 1)))
      (br $l)))
    (local.get $lo) (local.get $hi))
)"""


def limbs_seed(x, y):
    return [x, y, x ^ y, (x * y) & M64]


def to_int(limbs):
    return sum(v << (64 * k) for k, v in enumerate(limbs))


def wide_bignum_oracle(exp, a):
    if exp == "mul256":
        r = to_int(limbs_seed(a[0], a[1])) * to_int(limbs_seed(a[2], a[3]))
        l = [(r >> (64 * k)) & M64 for k in range(8)]
        return False, [l[0] ^ l[3] ^ l[5] ^ l[7]]
    if exp == "addsub256":
        lo, hi = o_add128(a[0], a[1], a[2], a[3])
        if hi < a[1]:
            return False, o_sub128(lo, hi, a[3], a[2])
        mlo, mhi = o_mul_wide_s(a[2], a[3])
        return False, o_sub128(lo, hi, mlo, mhi)
    if exp == "acc":
        s = sum(a[0] * ((a[1] + k) & M64) for k in range(a[2])) & ((1 << 128) - 1)
        return False, [s & M64, s >> 64]
    return None


def gen_wide_fuzz(rng, fid):
    """A random straight-line i64 program over 4 params mixing wide ops with i64 ops, locals and
    multi-value blocks. Returns (wat_func, python_eval)."""
    ops = []
    prog = []  # python closures over (stack, locals)
    depth = 0
    nloc = 6
    for _ in range(rng.randint(6, 40)):
        choices = ["get", "const"]
        if depth >= 1:
            choices += ["set", "tee", "unop"]
        if depth >= 2:
            choices += ["bin", "mulw", "mulw", "blk"]
        if depth >= 3:
            choices += ["sel"]
        if depth >= 4:
            choices += ["add128", "sub128", "add128", "sub128"]
        c = rng.choice(choices)
        if c == "get":
            x = rng.randrange(nloc)
            ops.append(f"local.get {x}")
            prog.append(lambda s, l, x=x: s.append(l[x]))
            depth += 1
        elif c == "const":
            v = rng.choice(EDGES64 + [rng.getrandbits(64)])
            ops.append(f"i64.const {s64(v)}")
            prog.append(lambda s, l, v=v: s.append(v))
            depth += 1
        elif c == "set":
            x = rng.randrange(nloc)
            ops.append(f"local.set {x}")
            prog.append(lambda s, l, x=x: l.__setitem__(x, s.pop()))
            depth -= 1
        elif c == "tee":
            x = rng.randrange(nloc)
            ops.append(f"local.tee {x}")
            prog.append(lambda s, l, x=x: l.__setitem__(x, s[-1]))
        elif c == "unop":
            ops.append("i64.popcnt" if rng.random() < 0.3 else "i64.const 1 i64.rotl")
            if ops[-1] == "i64.popcnt":
                prog.append(lambda s, l: s.append(bin(s.pop()).count("1")))
            else:
                prog.append(lambda s, l: s.append(((s[-1] << 1) | (s.pop() >> 63)) & M64))
        elif c == "bin":
            o = rng.choice(["add", "sub", "mul", "xor", "or", "and"])
            ops.append(f"i64.{o}")
            f = {"add": lambda a, b: a + b, "sub": lambda a, b: a - b, "mul": lambda a, b: a * b,
                 "xor": lambda a, b: a ^ b, "or": lambda a, b: a | b, "and": lambda a, b: a & b}[o]
            prog.append(lambda s, l, f=f: s.append(f(*(lambda b, a: (a, b))(s.pop(), s.pop())) & M64))
            depth -= 1
        elif c == "mulw":
            sg = rng.random() < 0.5
            ops.append("i64.mul_wide_s" if sg else "i64.mul_wide_u")
            f = o_mul_wide_s if sg else o_mul_wide_u
            prog.append(lambda s, l, f=f: s.extend(f(*(lambda b, a: (a, b))(s.pop(), s.pop()))))
        elif c in ("add128", "sub128"):
            ops.append(f"i64.{c}")
            f = o_add128 if c == "add128" else o_sub128

            def w(s, l, f=f):
                bhi, blo, ahi, alo = s.pop(), s.pop(), s.pop(), s.pop()
                s.extend(f(alo, ahi, blo, bhi))
            prog.append(w)
            depth -= 2
        elif c == "sel":
            ops.append("i64.const 0 i64.ne select")

            def sel(s, l):
                cnd, b, a = s.pop(), s.pop(), s.pop()
                s.append(a if cnd != 0 else b)
            prog.append(sel)
            depth -= 2
        elif c == "blk":
            # a (i64 i64) -> (i64 i64) block containing a wide op and a conditional early exit
            kind = rng.choice(["mul_wide_u", "mul_wide_s"])
            ops.append(f"(block (param i64 i64) (result i64 i64) i64.{kind} local.get 0 i64.const 1 i64.and i32.wrap_i64 "
                       f"br_if 0 i64.const 3 i64.xor)")
            f = o_mul_wide_u if kind == "mul_wide_u" else o_mul_wide_s

            def blk(s, l, f=f):
                b, a = s.pop(), s.pop()
                lo, hi = f(a, b)
                if l[0] & 1:
                    s.extend([lo, hi])
                else:
                    s.extend([lo, hi ^ 3])
            prog.append(blk)
    # fold to two results
    while depth < 2:
        ops.append(f"local.get {rng.randrange(nloc)}")
        x = int(ops[-1].split()[1])
        prog.append(lambda s, l, x=x: s.append(l[x]))
        depth += 1
    while depth > 2:
        ops.append("i64.xor")
        prog.append(lambda s, l: s.append(s.pop() ^ s.pop()))
        depth -= 1
    wat = (f'  (func (export "f{fid}") (param i64 i64 i64 i64) (result i64 i64) (local i64 i64)\n    '
           + "\n    ".join(ops) + ")\n")

    def ev(a):
        s = []
        l = list(a) + [0, 0]
        for p in prog:
            p(s, l)
        return [s[0] & M64, s[1] & M64]
    return wat, ev


def gen_wide_loop(rng, fid):
    """A counted loop whose body feeds wide ops from locals and writes both halves back to locals
    (local.set / local.tee): the pattern where a JIT homes loop-carried locals in the registers
    the wide ops read and write. Returns (wat_func, python_eval)."""
    nloc = 6  # locals 0..2 are params (a, b, n), 3..5 extra
    stmts, evs = [], []
    for _ in range(rng.randint(2, 6)):
        op = rng.choice(["add128", "sub128", "mul_wide_u", "mul_wide_s"])
        n_in = 4 if op in ("add128", "sub128") else 2
        srcs = [rng.choice([0, 1, 3, 4, 5]) for _ in range(n_in)]
        hi_dst, lo_dst = rng.choice([0, 1, 3, 4, 5]), rng.choice([0, 1, 3, 4, 5])
        tee = rng.random() < 0.4
        code = " ".join(f"local.get {x}" for x in srcs) + f" i64.{op} local.set {hi_dst}"
        if tee:
            code += f" local.tee {lo_dst} local.get {rng.choice([0, 1, 3, 4, 5])} i64.xor local.set {lo_dst}"
        else:
            code += f" local.set {lo_dst}"
        stmts.append(code)
        f = {"add128": o_add128, "sub128": o_sub128, "mul_wide_u": o_mul_wide_u, "mul_wide_s": o_mul_wide_s}[op]
        xsrc = int(code.split()[-4]) if tee else None

        def ev(l, f=f, srcs=srcs, hi_dst=hi_dst, lo_dst=lo_dst, tee=tee, xsrc=xsrc):
            lo, hi = f(*[l[x] for x in srcs])
            l[hi_dst] = hi
            if tee:
                l[lo_dst] = lo
                l[lo_dst] = lo ^ l[xsrc]
            else:
                l[lo_dst] = lo
        evs.append(ev)
    body = "\n        ".join(stmts)
    wat = (f'  (func (export "g{fid}") (param i64 i64 i64) (result i64 i64) (local i64 i64 i64)\n'
           f'    (local.set 2 (i64.and (local.get 2) (i64.const 15)))\n'
           f'    (block $done (loop $top\n'
           f'      (br_if $done (i64.eqz (local.get 2)))\n'
           f'        {body}\n'
           f'      (local.set 2 (i64.sub (local.get 2) (i64.const 1)))\n'
           f'      (br $top)))\n'
           f'    local.get 0 local.get 3 i64.xor local.get 1 local.get 4 i64.xor local.get 5 i64.add)\n')

    def run(a):
        l = list(a) + [0, 0, 0]
        l[2] &= 15
        while l[2]:
            for e in evs:
                e(l)
            l[2] -= 1
        return [(l[0] ^ l[3]) & M64, ((l[1] ^ l[4]) + l[5]) & M64]
    return wat, run


def suite_wide(td, args, tally, rng):
    sigs = {"add128": (4, 2), "sub128": (4, 2), "mul_wide_u": (2, 2), "mul_wide_s": (2, 2),
            "add128_const": (2, 2), "sub128_hi_only": (4, 1), "mul_lo_only": (2, 1), "mul_xor": (2, 1),
            "mul_sq": (1, 2), "add_self": (2, 2), "deep": (4, 1)}
    calls = []
    e8 = [0, 1, 0x7FFF_FFFF_FFFF_FFFF, 0x8000_0000_0000_0000, M64, M32, 1 << 32, 0xDEAD_BEEF_0123_4567]
    for a in e8:
        for b in e8:
            for c in e8:
                for d in e8:
                    calls.append(("add128", [a, b, c, d]))
                    calls.append(("sub128", [a, b, c, d]))
    for a in EDGES64:
        for b in EDGES64:
            calls += [("mul_wide_u", [a, b]), ("mul_wide_s", [a, b]), ("mul_xor", [a, b]),
                      ("mul_lo_only", [a, b]), ("add128_const", [a, b]), ("add_self", [a, b])]
        calls.append(("mul_sq", [a]))
    for _ in range(400):
        r = [rng.getrandbits(64) for _ in range(4)]
        calls += [("add128", r), ("sub128", r), ("mul_wide_u", r[:2]), ("mul_wide_s", r[:2]),
                  ("sub128_hi_only", r), ("deep", r)]
    check_module(tally, "wide", td, "wide_direct", WIDE_DIRECT, sigs, calls, wide_direct_oracle, args)

    sigs = {"mul256": (4, 1), "addsub256": (4, 2), "acc": (3, 2)}
    calls = []
    for _ in range(60):
        r = [rng.choice(EDGES64 + [rng.getrandbits(64)]) for _ in range(4)]
        calls += [("mul256", r), ("addsub256", r), ("acc", [r[0], r[1], rng.randrange(0, 40)])]
    check_module(tally, "wide", td, "wide_bignum", WIDE_BIGNUM, sigs, calls, wide_bignum_oracle, args)

    # Seeded random programs: each function checked against its Python evaluation.
    nf = max(1, args.fuzz)
    funcs, evals = [], []
    for k in range(nf):
        w, ev = gen_wide_fuzz(rng, k)
        funcs.append(w)
        evals.append(ev)
    wat = "(module\n" + "".join(funcs) + ")"
    sigs = {f"f{k}": (4, 2) for k in range(nf)}
    calls = []
    for k in range(nf):
        for _ in range(4):
            calls.append((f"f{k}", [rng.choice(EDGES64 + [rng.getrandbits(64)]) for _ in range(4)]))

    def fuzz_oracle(exp, a):
        return False, evals[int(exp[1:])](a)
    check_module(tally, "wide", td, "wide_fuzz", wat, sigs, calls, fuzz_oracle, args)

    # Loop-carried locals around wide ops (register-homed locals in the JITs).
    funcs, evals = [], []
    for k in range(nf):
        w, ev = gen_wide_loop(rng, k)
        funcs.append(w)
        evals.append(ev)
    wat = "(module\n" + "".join(funcs) + ")"
    sigs = {f"g{k}": (3, 2) for k in range(nf)}
    calls = []
    for k in range(nf):
        for _ in range(3):
            calls.append((f"g{k}", [rng.choice(EDGES64 + [rng.getrandbits(64)]) for _ in range(2)] + [rng.randrange(16)]))

    def loop_oracle(exp, a):
        return False, evals[int(exp[1:])](a)
    check_module(tally, "wide", td, "wide_loop", wat, sigs, calls, loop_oracle, args)


# ---------------------------------------------------------------------------------------------
# 2. custom-page-sizes (memory limits flag 0x08 + page-size log2)
# ---------------------------------------------------------------------------------------------

def wasm_interp_oracle(wasm, types):
    """Independent oracle: wabt's wasm-interp (--enable-custom-page-sizes), one fresh instance per
    call. types: {export: ([param types], [result types])}."""
    def oracle(exp, cargs):
        pts, rts = types[exp]
        cmd = ["wasm-interp", "--enable-all", wasm, "-r", exp]
        for t, v in zip(pts, cargs):
            bits = 32 if t == "i32" else 64
            v &= (1 << bits) - 1
            cmd += ["-a", f"{t}:{v}"]
        r = subprocess.run(cmd, capture_output=True, text=True)
        out = (r.stdout + r.stderr).strip().splitlines()
        line = next((l for l in out if l.startswith(exp + "(")), out[-1] if out else "")
        if line.startswith("error initializing module"):
            return True, []  # instantiation trap (e.g. an out-of-bounds data segment)
        if "=>" not in line:
            raise RuntimeError(f"wasm-interp gave no result for {exp}{cargs}: {out}")
        if "=> error" in line:
            return True, []
        vals = line.split("=>", 1)[1].strip() if "=>" in line else ""
        res = []
        for tok in [x.strip() for x in vals.split(",") if x.strip()]:
            t, v = tok.split(":")
            res.append(int(v) & (M32 if t == "i32" else M64))
        return False, res
    return oracle


PAGES_SMALL = """(module
  (memory 3 10 (pagesize 1))
  (data (i32.const 0) "abc")
  (func (export "size") (result i32) memory.size)
  (func (export "ld") (param i32) (result i32) local.get 0 i32.load8_u)
  (func (export "ld32") (param i32) (result i32) local.get 0 i32.load)
  (func (export "ld64") (param i32) (result i64) local.get 0 i64.load offset=1)
  (func (export "st") (param i32 i32) (result i32)
    local.get 0 local.get 1 i32.store8 local.get 0 i32.load8_u)
  (func (export "gl") (param i32 i32) (result i32 i32)
    local.get 0 memory.grow local.get 1 i32.load8_u)
  (func (export "grow2") (param i32 i32) (result i32 i32 i32)
    local.get 0 memory.grow local.get 1 memory.grow memory.size)
  (func (export "fill") (param i32 i32 i32) (result i32)
    local.get 0 local.get 1 local.get 2 memory.fill local.get 0 i32.load8_u)
  (func (export "copy") (param i32 i32 i32) (result i32)
    local.get 0 local.get 1 local.get 2 memory.copy local.get 0 i32.load8_u)
  (func (export "grow_st") (param i32 i32) (result i32)
    ;; grow, then write the last byte of the new memory and read it back
    local.get 0 memory.grow drop
    local.get 1 i32.const 90 i32.store8 local.get 1 i32.load8_u))"""

PAGES_NOMAX = """(module
  (memory 0 (pagesize 1))
  (func (export "size") (result i32) memory.size)
  (func (export "ld") (param i32) (result i32) local.get 0 i32.load8_u)
  (func (export "grow") (param i32) (result i32 i32) local.get 0 memory.grow memory.size)
  (func (export "grow_ld16") (param i32 i32) (result i32)
    local.get 0 memory.grow drop local.get 1 i32.load16_u))"""

# Explicit 64 KiB page size: flag 0x08 with log2 16 must behave exactly like Wasm 2.0 limits
# and stays native in the JIT.
PAGES_BIG = """(module
  (memory 1 3 (pagesize 65536))
  (func (export "size") (result i32) memory.size)
  (func (export "ld") (param i32) (result i32) local.get 0 i32.load8_u)
  (func (export "gl") (param i32 i32) (result i32 i32)
    local.get 0 memory.grow local.get 1 i32.load8_u))"""

PAGES_DATA_OOB = """(module
  (memory 2 (pagesize 1))
  (data (i32.const 1) "ab")
  (func (export "size") (result i32) memory.size))"""


def gen_pages_fuzz(rng, fid):
    """A straight-line function over 1-byte pages: grows, loads, stores, fills and copies near
    the moving bound, folded into an i32 checksum (traps are part of the observable result)."""
    lines = [f'  (func (export "f{fid}") (param $a i32) (result i32) (local $acc i32)']
    def acc(expr):
        lines.append(f"    (local.set $acc (i32.add (i32.mul (local.get $acc) (i32.const 31)) {expr}))")
    def addr():
        return f"(i32.add (local.get $a) (i32.const {rng.choice([0, 1, 2, 3, 5, 7, 8, 15, 16, 31, 64])}))"
    for _ in range(rng.randrange(3, 10)):
        k = rng.randrange(8)
        if k == 0:
            acc(f"(memory.grow (i32.const {rng.choice([0, 1, 2, 3, 7, 16, 100, 1000])}))")
        elif k == 1:
            acc("(memory.size)")
        elif k == 2:
            lines.append(f"    (i32.store8 {addr()} (i32.const {rng.randrange(256)}))")
        elif k == 3:
            acc(f"(i32.load8_u {addr()})")
        elif k == 4:
            acc(f"(i32.load {addr()})")
        elif k == 5:
            acc(f"(i32.wrap_i64 (i64.load offset={rng.choice([0, 1, 4])} {addr()}))")
        elif k == 6:
            lines.append(f"    (memory.fill {addr()} (i32.const {rng.randrange(256)}) (i32.const {rng.randrange(0, 9)}))")
        else:
            lines.append(f"    (memory.copy {addr()} {addr()} (i32.const {rng.randrange(0, 9)}))")
    lines.append("    (local.get $acc))")
    return "\n".join(lines) + "\n"


def binary_module(sections):
    return b"\x00asm\x01\x00\x00\x00" + b"".join(bytes([sid]) + leb(len(body)) + body for sid, body in sections)


def leb(n):
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        out.append(b | (0x80 if n else 0))
        if not n:
            return bytes(out)


def pages_validation_cases():
    mem = lambda lim: [(5, b"\x01" + lim)]
    cases = {
        "mem_flag8_log0": mem(b"\x08\x01\x00"),
        "mem_flag8_log16": mem(b"\x08\x01\x10"),
        "mem_flag9_log0": mem(b"\x09\x02\x05\x00"),
        "mem_flag9_log16_max_gt": mem(b"\x09\x01\x80\x80\x04\x10"),   # max 65537 x 64 KiB
        "mem_flag9_log0_max_big": mem(b"\x09\x00\xff\xff\xff\xff\x0f\x00"),  # max 2^32-1 bytes
        "mem_flag8_log0_min_big": mem(b"\x08\x80\x80\x04\x00"),  # 65537 one-byte pages
        "mem_flag8_log16_min_big": mem(b"\x08\x80\x80\x04\x10"),
        "mem_flag8_log1": mem(b"\x08\x01\x01"),
        "mem_flag8_log2": mem(b"\x08\x01\x02"),
        "mem_flag8_log15": mem(b"\x08\x01\x0f"),
        "mem_flag8_log17": mem(b"\x08\x01\x11"),
        "mem_flag8_log_overlong": mem(b"\x08\x01\x80\x00"),
        "mem_flag8_log_truncated": mem(b"\x08\x01"),
        "mem_flag9_min_gt_max": mem(b"\x09\x05\x02\x00"),
        "mem_flag10": mem(b"\x0a\x01\x00"),
        "mem_flag0c_memory64": mem(b"\x0c\x01\x00"),  # memory64 + custom page size
        "table_flag8": [(4, b"\x01\x70\x08\x01\x00")],
        "import_mem_flag8_log0": [(2, b"\x01\x01m\x01m\x02\x08\x01\x00")],
        "import_mem_flag8_log3": [(2, b"\x01\x01m\x01m\x02\x08\x01\x03")],
    }
    return [(k, binary_module(v)) for k, v in cases.items()]


def suite_pages(td, args, tally, rng):
    # Validation verdicts against wabt's wasm-validate --enable-custom-page-sizes.
    emit = build_aot_emit(td)
    for name, data in pages_validation_cases():
        path = os.path.join(td, f"pv_{name}.wasm")
        with open(path, "wb") as f:
            f.write(data)
        ref = subprocess.run(["wasm-validate", "--enable-custom-page-sizes", path], capture_output=True).returncode == 0
        r = subprocess.run([emit, "--validate", path], capture_output=True, text=True)
        ours = r.stdout.strip() == "status=0"
        tally.add("pages", ref == ours, f"validate {name}: wabt={ref} clever_wasm={ours} ({r.stdout.strip()})")

    def run_types(wat, name, types, calls, native):
        wasm = wat2wasm(wat, td, name)
        sigs = {e: (len(p), len(r)) for e, (p, r) in types.items()}
        check_module(tally, "pages", td, name, wat, sigs, calls, wasm_interp_oracle(wasm, types), args, native=native)

    I = "i32"
    types = {"size": ([], [I]), "ld": ([I], [I]), "ld32": ([I], [I]), "ld64": ([I], ["i64"]),
             "st": ([I, I], [I]), "gl": ([I, I], [I, I]), "grow2": ([I, I], [I, I, I]),
             "fill": ([I, I, I], [I]), "copy": ([I, I, I], [I]), "grow_st": ([I, I], [I])}
    calls = [("size", [])]
    for a in [0, 1, 2, 3, 4, 9, 10, M32]:
        calls += [("ld", [a]), ("ld32", [a]), ("ld64", [a]), ("st", [a, 0xA5])]
    for d in [0, 1, 2, 6, 7, 8, M32]:
        for a in [2, 3, 4, 8, 9, 10]:
            calls.append(("gl", [d, a]))
        for d2 in [0, 1, 4, 7]:
            calls.append(("grow2", [d, d2]))
        calls.append(("grow_st", [d, (2 + d) & M32]))
        calls.append(("grow_st", [d, (3 + d) & M32]))
    for a in [0, 1, 2, 3]:
        for n in [0, 1, 2, 3, 4]:
            calls += [("fill", [a, 0x5A, n]), ("copy", [a, 0, n]), ("copy", [0, a, n])]
    # Small-page modules run in the interpreter on every JIT backend (per-function fallback).
    run_types(PAGES_SMALL, "pages_small", types, calls, native=False)

    types = {"size": ([], [I]), "ld": ([I], [I]), "grow": ([I], [I, I]), "grow_ld16": ([I, I], [I])}
    calls = [("size", []), ("ld", [0])]
    for d in [0, 1, 2, 100, 65535, 65536, 65537, 262144]:
        calls += [("grow", [d]), ("grow_ld16", [d, max(0, d - 2)]), ("grow_ld16", [d, max(0, d - 1)])]
    run_types(PAGES_NOMAX, "pages_nomax", types, calls, native=False)

    types = {"size": ([], [I]), "ld": ([I], [I]), "gl": ([I, I], [I, I])}
    calls = [("size", []), ("ld", [65535]), ("ld", [65536])]
    for d in [0, 1, 2, 3]:
        for a in [65535, 65536, 131071, 131072, 196608]:
            calls.append(("gl", [d, a]))
    run_types(PAGES_BIG, "pages_big", types, calls, native=True)

    run_types(PAGES_DATA_OOB, "pages_data_oob", {"size": ([], [I])}, [("size", [])], native=False)

    nf = max(1, args.fuzz)
    funcs = [gen_pages_fuzz(rng, k) for k in range(nf)]
    lo = rng.randrange(0, 48)
    hdr = f"(memory {lo} {lo + rng.randrange(0, 64)} (pagesize 1))" if rng.random() < 0.5 else f"(memory {lo} (pagesize 1))"
    wat = "(module\n  " + hdr + '\n  (data (i32.const 0) "\\01\\02\\03\\04\\05\\06\\07")\n' + "".join(funcs) + ")" if lo >= 7 else \
          "(module\n  " + hdr + "\n" + "".join(funcs) + ")"
    types = {f"f{k}": ([I], [I]) for k in range(nf)}
    calls = []
    for k in range(nf):
        for a in rng.sample([0, 1, 2, 3, 4, 6, 8, 16, 40, 100, 1000, M32 - 3], 2):
            calls.append((f"f{k}", [a]))
    run_types(wat, "pages_fuzz", types, calls, native=False)


# ---------------------------------------------------------------------------------------------
# 3. branch-hinting (metadata.code.branch_hint custom section)
# ---------------------------------------------------------------------------------------------

def gen_hint_fuzz(rng, fid, nhints):
    """Structured control flow over an i32 parameter with branch hints on if / br_if. Returns the
    function text; nhints[0] counts the hints emitted."""
    out = []
    def hint():
        if rng.random() < 0.7:
            nhints[0] += 1
            return f'(@metadata.code.branch_hint "\\{rng.randrange(2):02x}") '
        return ""
    def expr(depth):
        k = rng.randrange(5 if depth < 3 else 2)
        if k == 0:
            return f"(i32.const {rng.randrange(-50, 50)})"
        if k == 1:
            return f"(i32.{rng.choice(['add', 'xor', 'mul', 'sub'])} (local.get $x) (i32.const {rng.randrange(1, 9)}))"
        if k == 2:
            cond = f"(i32.{rng.choice(['lt_s', 'gt_u', 'eq', 'ne'])} (local.get $x) (i32.const {rng.randrange(-4, 12)}))"
            return f"{cond} {hint()}if (result i32) {expr(depth + 1)} else {expr(depth + 1)} end"
        if k == 3:
            cond = f"(i32.and (local.get $x) (i32.const {1 << rng.randrange(4)}))"
            return f"(block (result i32) {expr(depth + 1)} {cond} {hint()}br_if 0 drop {expr(depth + 1)})"
        return (f"(loop $l (result i32) (local.set $x (i32.add (local.get $x) (i32.const 1))) "
                f"(i32.lt_u (i32.and (local.get $x) (i32.const 7)) (i32.const 5)) {hint()}br_if $l {expr(depth + 1)})")
    out.append(f'  (func (export "f{fid}") (param $x i32) (result i32)\n    {expr(0)})\n')
    return "".join(out)


def strip_custom(data, name):
    """Split a module into sections; return (bytes without the named custom section, its payload
    span in the original bytes or None)."""
    def uleb_at(b, p):
        r = s = 0
        while True:
            x = b[p]; p += 1
            r |= (x & 0x7F) << s; s += 7
            if not x & 0x80:
                return r, p
    out, p, span = bytearray(data[:8]), 8, None
    while p < len(data):
        sid = data[p]
        size, body = uleb_at(data, p + 1)
        end = body + size
        if sid == 0:
            nl, np_ = uleb_at(data, body)
            if data[np_:np_ + nl] == name.encode():
                span = (np_ + nl, end)
                p = end
                continue
        out += data[p:end]
        p = end
    return bytes(out), span


def with_custom(data, name, content):
    """Insert a custom section `name` with `content` right before the code section (id 10)."""
    payload = leb(len(name)) + name.encode() + content
    sec = b"\x00" + leb(len(payload)) + payload
    p = 8
    def uleb_at(b, q):
        r = s = 0
        while True:
            x = b[q]; q += 1
            r |= (x & 0x7F) << s; s += 7
            if not x & 0x80:
                return r, q
    while p < len(data):
        if data[p] == 10:
            return data[:p] + sec + data[p:]
        size, body = uleb_at(data, p + 1)
        p = body + size
    return data + sec


def suite_hints(td, args, tally, rng):
    BH = "metadata.code.branch_hint"
    nf = max(4, args.fuzz)
    nh = [0]
    funcs = [gen_hint_fuzz(rng, k, nh) for k in range(nf)]
    wat = "(module\n" + "".join(funcs) + ")"
    wasm = wat2wasm(wat, td, "hints_fuzz")
    data = open(wasm, "rb").read()
    plain, span = strip_custom(data, BH)
    tally.add("hints", span is not None and nh[0] > 0, f"hints_fuzz carries a {BH} section ({nh[0]} hints)")
    types = {f"f{k}": (["i32"], ["i32"]) for k in range(nf)}
    sigs = {e: (1, 1) for e in types}
    calls = [(f"f{k}", [a & M32]) for k in range(nf) for a in rng.sample([0, 1, 2, 3, 4, 5, 7, 8, 11, -1, -3, 100], 3)]
    oracle = wasm_interp_oracle(wasm, types)
    check_module(tally, "hints", td, "hints_fuzz", data, sigs, calls, oracle, args)
    # Honored in AOT-C: one __builtin_expect per hinted if / br_if (generated code has no dead code).
    if not args.no_aot:
        c = open(os.path.join(td, "aot_hints_fuzz.c")).read()
        n = c.count("if(__builtin_expect((uint32_t)")
        tally.add("hints", n == nh[0], f"hints_fuzz AOT-C: {n} __builtin_expect for {nh[0]} hints")
    # Identical observable behaviour without the section.
    check_module(tally, "hints", td, "hints_plain", plain, sigs, calls, oracle, args)

    # Polarity on a fixed module: "\00" on an if (then-branch unlikely) and "\01" on a br_if.
    pol = """(module (func (export "f") (param i32) (result i32)
  local.get 0 (@metadata.code.branch_hint "\\00") if (result i32) i32.const 1 else
  block (result i32) i32.const 7 local.get 0 (@metadata.code.branch_hint "\\01") br_if 0 drop i32.const 9 end end))"""
    check_module(tally, "hints", td, "hints_polarity", pol, {"f": (1, 1)}, [("f", [0]), ("f", [1]), ("f", [2])],
                 lambda e, a: (False, [1 if a[0] else 9]), args)
    if not args.no_aot:
        c = open(os.path.join(td, "aot_hints_polarity.c")).read()
        ok = "if(__builtin_expect((uint32_t)s0==0,1))goto " in c and "if(__builtin_expect((uint32_t)s1!=0,1)){" in c
        tally.add("hints", ok, "hints_polarity: if \\00 -> expect(cond==0, 1); br_if \\01 -> expect(cond!=0, 1)")

    # Malformed hint sections are ignored (a custom section never affects validity or semantics).
    content = data[span[0]:span[1]]
    bad = {
        "value2": content[:-1] + b"\x02",
        "size2": None,
        "trailing": content + b"\x00",
        "truncated": content[:-2],
        "empty": b"",
        "func_order": leb(2) + leb(1) + leb(0) + leb(0) + leb(0),
        "dup_offset": leb(1) + leb(0) + leb(2) + leb(5) + b"\x01\x01" + leb(5) + b"\x01\x00",
        "offset_past_end": leb(1) + leb(0) + leb(1) + leb(100000) + b"\x01\x01",
        "func_oob": leb(1) + leb(nf + 5) + leb(1) + leb(1) + b"\x01\x01",
    }
    emit = build_aot_emit(td)
    for name, cont in bad.items():
        if cont is None:
            continue
        mod = with_custom(plain, BH, cont)
        path = os.path.join(td, f"hb_{name}.wasm")
        with open(path, "wb") as f:
            f.write(mod)
        ref = subprocess.run(["wasm-validate", path], capture_output=True).returncode == 0
        r = subprocess.run([emit, "--validate", path], capture_output=True, text=True)
        ours = r.stdout.strip() == "status=0"
        tally.add("hints", ours and ref == ours, f"validate hints/{name}: wabt={ref} clever_wasm={ours}")
        few = calls[: 3 * min(nf, 6)]
        check_module(tally, "hints", td, f"hb_{name}", mod, sigs, few, oracle, args)
        if not args.no_aot and name not in ("func_oob", "offset_past_end"):
            n = open(os.path.join(td, f"aot_hb_{name}.c")).read().count("__builtin_expect((uint32_t)")
            tally.add("hints", n == 0, f"hints/{name}: malformed section ignored by AOT-C ({n} hints applied)")


# ---------------------------------------------------------------------------------------------
# 4. simd128 (0xFD)
# ---------------------------------------------------------------------------------------------

sys.path.insert(0, HERE)
from simd_table import T as SIMD_T  # noqa: E402

SCALAR_LOCAL = {"i32": 3, "i64": 4, "f32": 5, "f64": 6}


def simd_instr(sub, lane=0, align=None, bad_type=False):
    """Folded WAT for one use of SIMD instruction `sub` inside a function with locals
    (v128 v128 v128 i32 i64 f32 f64); its result (if any) is dropped."""
    e = SIMD_T[sub]
    n, k = e["name"], e["kind"]
    al = f" align={1 << align}" if align is not None else ""
    v = "(local.get 3)" if bad_type else "(local.get 0)"
    if k == "load":
        return f"(drop ({n}{al} (i32.const 0)))"
    if k == "store":
        return f"({n}{al} (i32.const 0) {v})"
    if k == "loadlane":
        return f"(drop ({n}{al} {lane} (i32.const 0) {v}))"
    if k == "storelane":
        return f"({n}{al} {lane} (i32.const 0) {v})"
    if k == "const":
        return "(drop (v128.const i32x4 1 2 3 4))"
    if k == "shuffle":
        idx = " ".join(str((i * 3 + lane) % 32 if lane < 32 else lane) for i in range(16))
        return f"(drop ({n} {idx} {v} (local.get 1)))"
    if k == "splat":
        src = "(local.get 0)" if bad_type else f"(local.get {SCALAR_LOCAL[e['src']]})"
        return f"(drop ({n} {src}))"
    if k == "extract":
        return f"(drop ({n} {lane} {v}))"
    if k == "replace":
        return f"(drop ({n} {lane} {v} (local.get {SCALAR_LOCAL[e['ty']]})))"
    if k in ("un", "test"):
        return f"(drop ({n} {v}))"
    if k == "bin":
        return f"(drop ({n} {v} (local.get 1)))"
    if k == "tern":
        return f"(drop ({n} {v} (local.get 1) (local.get 2)))"
    return f"(drop ({n} {v} (local.get 3)))"  # shift


def simd_module(body):
    return ("(module (memory 1)\n  (func (param v128 v128 v128 i32 i64 f32 f64)\n    "
            + body + "))")


def simd_validation_cases():
    cases = []
    for sub, e in sorted(SIMD_T.items()):
        k = e["kind"]
        cases.append((f"ok_{sub}", simd_module(simd_instr(sub))))
        if k not in ("const", "splat") or k == "splat":
            if k != "const":
                cases.append((f"badtype_{sub}", simd_module(simd_instr(sub, bad_type=True))))
        if k in ("extract", "replace", "loadlane", "storelane"):
            lanes = e.get("lanes")
            cases.append((f"lane_max_{sub}", simd_module(simd_instr(sub, lane=lanes - 1))))
            cases.append((f"lane_oob_{sub}", simd_module(simd_instr(sub, lane=lanes))))
        if k in ("load", "store", "loadlane", "storelane"):
            cases.append((f"align_max_{sub}", simd_module(simd_instr(sub, align=e["align"]))))
            cases.append((f"align_oob_{sub}", simd_module(simd_instr(sub, align=e["align"] + 1))))
    cases.append(("shuffle_31", simd_module(simd_instr(13, lane=31))))
    cases.append(("shuffle_32", simd_module(simd_instr(13, lane=32))))
    return cases


def raw_simd_module(code):
    """A module with one function `() -> ()` (local v128) whose body is `code` (bytes)."""
    body = b"\x01\x01\x7b" + code + b"\x0b"
    return binary_module([(1, b"\x01\x60\x00\x00"), (3, b"\x01\x00"), (5, b"\x01\x00\x01"),
                          (10, b"\x01" + leb(len(body)) + body)])


def suite_simd_validate(td, tally):
    emit = build_aot_emit(td)
    items = []
    for name, wat in simd_validation_cases():
        src = os.path.join(td, f"sv_{name}.wat")
        path = os.path.join(td, f"sv_{name}.wasm")
        with open(src, "w") as f:
            f.write(wat)
        r = subprocess.run(["wat2wasm", "--enable-all", "--no-check", src, "-o", path], capture_output=True, text=True)
        if r.returncode != 0:
            tally.add("simd", False, f"simd validate {name}: wat2wasm --no-check failed: {r.stderr.strip()[:200]}")
            continue
        items.append((name, path))
    # Hand-encoded: reserved sub-opcodes, an over-long LEB, relaxed-SIMD with one operand too few and truncation.
    raw = {
        "sub_154": b"\x20\x00\xfd\x9a\x01\x1a",
        "sub_162": b"\x20\x00\xfd\xa2\x01\x1a",
        "sub_256_relaxed": b"\x20\x00\xfd\x80\x02\x1a",
        "sub_overlong_not": b"\x20\x00\xfd\xcd\x80\x80\x80\x00\x1a",
        "const_truncated": b"\xfd\x0c\x00\x00\x00",
        "lane_truncated": b"\x20\x00\xfd\x15",
    }
    for name, code in raw.items():
        path = os.path.join(td, f"sv_{name}.wasm")
        with open(path, "wb") as f:
            f.write(raw_simd_module(code))
        items.append((name, path))
    for name, path in items:
        ref = subprocess.run(["wasm-validate", path], capture_output=True).returncode == 0
        r = subprocess.run([emit, "--validate", path], capture_output=True, text=True)
        ours = r.stdout.strip() == "status=0"
        tally.add("simd", ref == ours, f"simd validate {name}: wabt={ref} clever_wasm={ours} ({r.stdout.strip()})")


# simd128 execution: one export per opcode (per lane / memarg for lane and memory ops), operands
# built from i64 params, results read back with i64x2.extract_lane. Float results are made
# deterministic in-module: NaN lanes are replaced by the canonical NaN (bitselect on x == x).

F32_EDGES = [0, 0x8000_0000, 0x3F80_0000, 0xBFC0_0000, 0x4020_0000, 0x3F00_0000, 0x3EFF_FFFF, 0x7F80_0000,
             0xFF80_0000, 0x7FC0_0000, 0x7F80_0001, 0xFFC0_0000, 0x7F7F_FFFF, 0x0000_0001, 0x4F32_D05E,
             0xCF32_D05E, 0x4F00_0000, 0xCF00_0000, 0x4F80_0000, 0x4E80_0000, 0x3FC0_0000, 0x4060_0000]
F64_EDGES = [0, 1 << 63, 0x3FF0_0000_0000_0000, 0xBFF8_0000_0000_0000, 0x4004_0000_0000_0000,
             0x3FE0_0000_0000_0000, 0x7FF0_0000_0000_0000, 0xFFF0_0000_0000_0000, 0x7FF8_0000_0000_0000,
             0x7FF0_0000_0000_0001, 0xFFF8_0000_0000_0000, 0x7FEF_FFFF_FFFF_FFFF, 1, 0x41E0_0000_0000_0000,
             0xC1E0_0000_0000_0000, 0x41EF_FFFF_FFE0_0000, 0x41F0_0000_0000_0000, 0x47EF_FFFF_E000_0000,
             0x3690_0000_0000_0000, 0x4012_0000_0000_0000]
SIMD_ADDRS = [0, 1, 5, 17, 100, 250, 65520, 65521, 65528, 65532, 65534, 65535, 65536, 0xFFFF_FFFF, 0xFFFF_FFF0]
SIMD_SHIFTS = [0, 1, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65, 127, 255, 0x8000_0001, 0xFFFF_FFFF]


def simd_lanes_value(rng):
    """A random 128-bit value (lo, hi), mostly assembled from per-shape edge cases."""
    mode = rng.randrange(8)
    if mode == 0:
        return rng.getrandbits(64), rng.getrandbits(64)
    w = [8, 16, 32, 64, 32, 64, 8][mode - 1]
    flt = mode in (5, 6)
    v = 0
    for i in range(128 // w):
        if flt:
            x = rng.choice(F32_EDGES if w == 32 else F64_EDGES + [rng.getrandbits(64)])
        else:
            m = (1 << w) - 1
            x = rng.choice([0, 1, 2, m, m >> 1, (m >> 1) + 1, (m >> 1) - 1, 0x55 & m, rng.getrandbits(w)])
        v |= (x & ((1 << w) - 1)) << (i * w)
    return v & M64, v >> 64


V_A = "(i64x2.replace_lane 1 (i64x2.splat (local.get 0)) (local.get 1))"
V_B = "(i64x2.replace_lane 1 (i64x2.splat (local.get 2)) (local.get 3))"
V_C = "(i64x2.replace_lane 1 (i64x2.splat (local.get 4)) (local.get 5))"
SCALAR_OF = {"i32": "(local.get 6)", "i64": "(local.get 0)", "f32": "(f32.reinterpret_i32 (local.get 6))",
             "f64": "(f64.reinterpret_i64 (local.get 4))"}
WIDEN = {"i32": "(i64.extend_i32_u {})", "i64": "{}", "f32": "(i64.extend_i32_u (i32.reinterpret_f32 {}))",
         "f64": "(i64.reinterpret_f64 {})"}
CANON = {32: "(v128.bitselect (local.get 7) (v128.const i32x4 0x7fc00000 0x7fc00000 0x7fc00000 0x7fc00000) (f32x4.eq (local.get 7) (local.get 7)))",
         64: "(v128.bitselect (local.get 7) (v128.const i64x2 0x7ff8000000000000 0x7ff8000000000000) (f64x2.eq (local.get 7) (local.get 7)))"}
NAN_FREE_FLOAT_OPS = {"abs", "neg", "pmin", "pmax", "convert_i32x4_s", "convert_i32x4_u", "convert_low_i32x4_s",
                      "convert_low_i32x4_u", "eq", "ne", "lt", "gt", "le", "ge"}
LOAD_W = {"v128.load8_lane": "i64.load8_u", "v128.load16_lane": "i64.load16_u",
          "v128.load32_lane": "i64.load32_u", "v128.load64_lane": "i64.load"}


def simd_float_out(e):
    """Lane width of a float result that may hold a (non-deterministic) NaN, else None."""
    name = e["name"]
    shape, op = name.split(".")
    if name == "f32x4.demote_f64x2_zero":
        return 32
    if name == "f64x2.promote_low_f32x4":
        return 64
    if shape in ("f32x4", "f64x2") and e["kind"] in ("un", "bin") and op not in NAN_FREE_FLOAT_OPS:
        return 32 if shape == "f32x4" else 64
    return None


def simd_exec_func(fname, sub, lane=0, offset=0, shuffle=None, canon=True):
    """WAT for export `fname`: (i64 alo ahi blo bhi clo chi, i32 s) -> (i64 i64)."""
    e = SIMD_T[sub]
    n, k = e["name"], e["kind"]
    off = f" offset={offset}" if offset else ""
    r0 = r1 = None
    pre = ""
    if k == "load":
        res = f"({n}{off} (local.get 6))"
    elif k == "loadlane":
        res = f"({n}{off} {lane} (local.get 6) {V_A})"
    elif k == "store":
        pre = f"({n}{off} (local.get 6) {V_A})"
        r0 = f"(i64.load{off} (local.get 6))"
        r1 = f"(i64.load offset={offset + 8} (local.get 6))"
    elif k == "storelane":
        st = n.replace("store", "load")
        pre = f"({n}{off} {lane} (local.get 6) {V_A})"
        r0 = f"({LOAD_W[st]}{off} (local.get 6))"
        r1 = "(i64.const 0)"
    elif k == "const":
        res = "(v128.const i32x4 0x01234567 0x89abcdef 0xdeadbeef 0x7fc00001)"
    elif k == "shuffle":
        res = f"({n} {' '.join(map(str, shuffle))} {V_A} {V_B})"
    elif k == "splat":
        res = f"({n} {SCALAR_OF[e['src']]})"
    elif k == "extract":
        r0 = WIDEN[e["ty"]].format(f"({n} {lane} {V_A})")
        r1 = "(i64.const 0)"
    elif k == "replace":
        res = f"({n} {lane} {V_A} {SCALAR_OF[e['ty']]})"
    elif k == "un":
        res = f"({n} {V_A})"
    elif k == "bin":
        res = f"({n} {V_A} {V_B})"
    elif k == "tern":
        res = f"({n} {V_A} {V_B} {V_C})"
    elif k == "test":
        r0 = f"(i64.extend_i32_u ({n} {V_A}))"
        r1 = "(i64.const 0)"
    else:  # shift
        res = f"({n} {V_A} (local.get 6))"
    if r0 is None:
        fw = simd_float_out(e) if canon else None
        out = CANON[fw] if fw else "(local.get 7)"
        pre += f"(local.set 7 {res}) (local.set 7 {out})"
        r0 = "(i64x2.extract_lane 0 (local.get 7))"
        r1 = "(i64x2.extract_lane 1 (local.get 7))"
    return (f'  (func (export "{fname}") (param i64 i64 i64 i64 i64 i64 i32) (result i64 i64) (local v128)\n'
            f"    {pre} {r0} {r1})\n")


def simd_exec_module(rng, canon=True):
    """(wat, [export names])"""
    funcs, names = [], []
    for sub, e in sorted(SIMD_T.items()):
        k = e["kind"]
        variants = [dict()]
        if k in ("extract", "replace", "loadlane", "storelane"):
            variants = [dict(lane=l) for l in range(e["lanes"])]
        if k in ("load", "store", "loadlane", "storelane"):
            variants += [dict(v, offset=7) for v in variants[:2]] + [dict(lane=0, offset=65530)]
        if k == "shuffle":
            variants = [dict(shuffle=list(range(16))), dict(shuffle=list(range(31, 15, -1))),
                        dict(shuffle=[0] * 16)] + [dict(shuffle=[rng.randrange(32) for _ in range(16)]) for _ in range(4)]
        for j, v in enumerate(variants):
            fname = f"s{sub}_{j}"
            funcs.append(simd_exec_func(fname, sub, canon=canon, **v))
            names.append(fname)
    data = bytes(rng.getrandbits(8) for _ in range(512))
    tail = bytes(rng.getrandbits(8) for _ in range(32))
    esc = lambda b: "".join(f"\\{x:02x}" for x in b)
    wat = ("(module (memory 1)\n"
           f'  (data (i32.const 0) "{esc(data)}")\n  (data (i32.const 65504) "{esc(tail)}")\n'
           + "".join(funcs) + ")")
    return wat, names


def simd_exec_args(rng, sub):
    e = SIMD_T[sub]
    a, b, c = simd_lanes_value(rng), simd_lanes_value(rng), simd_lanes_value(rng)
    k = e["kind"]
    if k in ("load", "store", "loadlane", "storelane"):
        s = rng.choice(SIMD_ADDRS + [rng.randrange(400)] * 6)
    elif k == "shift":
        s = rng.choice(SIMD_SHIFTS + [rng.getrandbits(32)])
    elif k in ("splat", "replace") and e.get("src", e.get("ty")) == "f32":
        s = rng.choice(F32_EDGES + [rng.getrandbits(32)])
    else:
        s = rng.choice([0, 1, 0x7F, 0x80, 0xFF, 0x7FFF, 0x8000, 0xFFFF, M32, 0x8000_0000, rng.getrandbits(32)])
    if k in ("splat", "replace") and e.get("src", e.get("ty")) == "f64":
        c = (rng.choice(F64_EDGES + [rng.getrandbits(64)]), c[1])
    return [a[0], a[1], b[0], b[1], c[0], c[1], s]


def suite_simd_exec(td, args, tally, rng, canon=True):
    """canon=False: raw NaN payloads, no oracle (wabt's NaN bits are not specified); the
    interpreter, JIT fallback and AOT-C must still agree bit for bit."""
    wat, names = simd_exec_module(rng, canon)
    per = max(4, args.fuzz // 8)
    calls = []
    for fname in names:
        sub = int(fname[1:].split("_")[0])
        for _ in range(per):
            calls.append((fname, simd_exec_args(rng, sub)))
    tag = "simd_exec" if canon else "simd_exec_raw"
    wasm = wat2wasm(wat, td, tag)
    types = {nm: (["i64"] * 6 + ["i32"], ["i64", "i64"]) for nm in names}
    sigs = {nm: (7, 2) for nm in names}
    with open(wasm, "rb") as f:
        binary = f.read()
    oracle = wasm_interp_oracle(wasm, types) if canon else None
    check_module(tally, "simd", td, tag, binary, sigs, calls, oracle, args,
                 native=False, aot=not getattr(args, "simd_no_aot", False), interp_only=True)


# v128 values through locals, params, results, blocks, branches, calls, select, drop and tee:
# slot-pair bookkeeping in the bytecode compiler (all functions: (i64 x4, i32) -> (i64 i64)).
SIMD_FLOW = """(module
  (type $vv (func (param v128 v128) (result v128)))
  (table 3 funcref)
  (elem (i32.const 0) $mix $swap2 $ivf)
  (global $g (mut i64) (i64.const 7))
  (func $mk (param i64 i64) (result v128)
    (i64x2.replace_lane 1 (i64x2.splat (local.get 0)) (local.get 1)))
  (func $mix (type $vv) (i32x4.add (local.get 0) (i8x16.shuffle 4 5 6 7 0 1 2 3 12 13 14 15 8 9 10 11 (local.get 1) (local.get 1))))
  (func $swap2 (param v128 v128) (result v128) (i64x2.sub (local.get 1) (local.get 0)))
  (func $pair (param i32 v128 i64 v128) (result v128 i32 v128)
    (local.get 3) (i32.add (local.get 0) (i32.wrap_i64 (local.get 2))) (local.get 1))
  (func $lo (param v128) (result i64) (i64x2.extract_lane 0 (local.get 0)))
  (func $vs (param v128 i32) (result v128) (i32x4.add (local.get 0) (i32x4.splat (local.get 1))))
  (func $ivf (param i64 v128 f32) (result f32 v128 i64)
    (f32.add (local.get 2) (f32.const 1.5)) (i64x2.add (local.get 1) (i64x2.splat (local.get 0))) (local.get 0))
  (type $ivf_t (func (param i64 v128 f32) (result f32 v128 i64)))
  (func $out (param v128) (result i64 i64)
    (i64x2.extract_lane 0 (local.get 0)) (i64x2.extract_lane 1 (local.get 0)))
  (func (export "locals") (param i64 i64 i64 i64 i32) (result i64 i64)
    (local $x v128) (local i32) (local $y v128) (local f64) (local $z v128)
    (local.set $x (call $mk (local.get 0) (local.get 1)))
    (local.set 6 (i32.const 5))
    (local.set $y (call $mk (local.get 2) (local.get 3)))
    (local.set $z (i16x8.mul (local.get $x) (local.tee $y (i8x16.add (local.get $y) (local.get $x)))))
    (call $out (v128.xor (local.get $z) (i32x4.splat (i32.add (local.get 4) (local.get 6))))))
  (func (export "blocks") (param i64 i64 i64 i64 i32) (result i64 i64)
    (local $v v128)
    (local.set $v (call $mk (local.get 0) (local.get 1)))
    (call $out
      (block (result v128)
        (block (result v128)
          (br_if 0 (local.get $v) (i32.eqz (local.get 4)))
          (br_if 1 (i32x4.add (local.get $v) (local.get $v)) (i32.eq (local.get 4) (i32.const 1)))
          (br_table 0 1 0 (call $mk (local.get 2) (local.get 3)) (i32.and (local.get 4) (i32.const 3))))
        (i64x2.splat (i64.const 1)) (i64x2.add))))
  (func (export "ifs") (param i64 i64 i64 i64 i32) (result i64 i64)
    (call $out
      (if (result v128) (i32.and (local.get 4) (i32.const 1))
        (then (call $mk (local.get 0) (local.get 1)))
        (else (if (result v128) (i32.and (local.get 4) (i32.const 2))
          (then (call $mk (local.get 2) (local.get 3)))
          (else (v128.const i32x4 1 2 3 4)))))))
  (func (export "params_block") (param i64 i64 i64 i64 i32) (result i64 i64)
    (call $out
      (call $mk (local.get 0) (local.get 1))
      (call $mk (local.get 2) (local.get 3))
      (block (param v128 v128) (result v128) (i16x8.sub))))
  (func (export "loop") (param i64 i64 i64 i64 i32) (result i64 i64)
    (local $acc v128) (local $i i32)
    (local.set $acc (call $mk (local.get 0) (local.get 1)))
    (loop $l
      (local.set $acc (i32x4.add (i8x16.swizzle (local.get $acc) (call $mk (local.get 2) (local.get 3))) (local.get $acc)))
      (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (i32.and (local.get 4) (i32.const 15)))))
    (call $out (local.get $acc)))
  (func (export "loop_param") (param i64 i64 i64 i64 i32) (result i64 i64)
    (call $out
      (call $mk (local.get 0) (local.get 1))
      (loop $l (param v128) (result v128)
        (i64x2.add (call $mk (local.get 2) (local.get 3)))
        (local.set 4 (i32.sub (local.get 4) (i32.const 1)))
        (br_if $l (i32.gt_s (i32.and (local.get 4) (i32.const 7)) (i32.const 0))))))
  (func (export "select") (param i64 i64 i64 i64 i32) (result i64 i64)
    (call $out (select (result v128) (call $mk (local.get 0) (local.get 1)) (call $mk (local.get 2) (local.get 3)) (local.get 4))))
  (func (export "select_untyped") (param i64 i64 i64 i64 i32) (result i64 i64)
    (call $out (select (call $mk (local.get 0) (local.get 1)) (call $mk (local.get 2) (local.get 3)) (local.get 4))))
  (func (export "drop") (param i64 i64 i64 i64 i32) (result i64 i64)
    (local.get 0)
    (drop (call $mk (local.get 2) (local.get 3)))
    (local.get 1)
    (drop (i32.const 9))
    (drop (call $mk (local.get 1) (local.get 0))))
  (func (export "calls") (param i64 i64 i64 i64 i32) (result i64 i64)
    (local $a v128) (local $b v128) (local $k i32)
    (local.set $a (call $mk (local.get 0) (local.get 1)))
    (local.set $b (call $mk (local.get 2) (local.get 3)))
    (call $pair (local.get 4) (local.get $a) (local.get 0) (local.get $b))
    (local.set $a) (local.set $k) (local.set $b)
    (call $out (call_indirect (type $vv) (local.get $a) (local.get $b) (i32.and (local.get $k) (i32.const 1)))))
  (func (export "mixed_stack") (param i64 i64 i64 i64 i32) (result i64 i64)
    ;; scalars below and above v128 values; v128 values used out of order
    (i64.extend_i32_u (local.get 4))
    (call $mk (local.get 0) (local.get 1))
    (local.get 2)
    (call $mk (local.get 3) (local.get 0))
    (call $lo)
    (i64.add)
    (global.set $g)
    (call $lo)
    (i64.mul (global.get $g)))
  (func (export "scalar_after_v128") (param i64 i64 i64 i64 i32) (result i64 i64)
    (local $f f32) (local $v v128) (local $k i64)
    (local.set $v (call $vs (call $mk (local.get 0) (local.get 1)) (local.get 4)))
    (call_indirect (type $ivf_t) (local.get 2) (local.get $v) (f32.reinterpret_i32 (local.get 4)) (i32.const 2))
    (local.set $k) (local.set $v) (local.set $f)
    (call $ivf (local.get $k) (local.get $v) (local.get $f))
    (local.set $k) (local.set $v) (local.set $f)
    (i64.xor (i64.extend_i32_u (i32.reinterpret_f32 (call $c32s (local.get $f)))) (i64x2.extract_lane 0 (local.get $v)))
    (i64.add (local.get $k) (i64x2.extract_lane 1 (local.get $v))))
  (func $c32s (param f32) (result f32)
    (select (f32.const nan) (local.get 0) (f32.ne (local.get 0) (local.get 0))))
  (func (export "dead_marks") (param i64 i64 i64 i64 i32) (result i64 i64)
    ;; a scalar right below each block; dead code inside pushes v128 values (const, local,
    ;; call results) and must not change the widths seen by drop / untyped select after it
    (local $v v128)
    (local.set $v (call $mk (local.get 2) (local.get 3)))
    (local.get 0)
    (block (br 0) (v128.const i64x2 1 2) (local.get $v) (call $mk (local.get 0) (local.get 1)) (unreachable))
    (local.get 1)
    (block (result i64) (i64.const 5) (br 0) (drop (local.get $v)) (local.get $v) (call $vs (local.get $v) (i32.const 1)) (drop) (drop))
    (drop)
    (call $mk (local.get 2) (local.get 0))
    (block (unreachable) (v128.const i64x2 3 4) (v128.const i64x2 5 6) (drop) (drop))
    (call $mk (local.get 1) (local.get 3))
    (if (i32.and (local.get 4) (i32.const 1)) (then (return (call $out (local.get $v)))) (else (nop)))
    (select (local.get 4))
    (local.set $v)
    (i64x2.extract_lane 1 (local.get $v))
    (if (result v128) (i32.eqz (local.get 4)) (then (br 0 (local.get $v)) (local.get $v)) (else (local.get $v)))
    (drop)
    (i64.add))
  (func (export "v128_export") (param v128 i32) (result v128 i32)
    (i8x16.add (local.get 0) (i8x16.splat (local.get 1))) (i32.add (local.get 1) (i32.const 1)))
  (func (export "mem") (param i64 i64 i64 i64 i32) (result i64 i64)
    (v128.store offset=3 (i32.and (local.get 4) (i32.const 255)) (call $mk (local.get 0) (local.get 1)))
    (v128.store8_lane 7 (i32.const 300) (call $mk (local.get 2) (local.get 3)))
    (call $out (i64x2.add (v128.load offset=1 (i32.and (local.get 4) (i32.const 255)))
                          (v128.load64_zero (i32.const 296)))))
  (memory 1))"""


def suite_simd_flow(td, args, tally, rng):
    names = ["locals", "blocks", "ifs", "params_block", "loop", "loop_param", "select", "select_untyped",
             "drop", "calls", "mixed_stack", "mem", "scalar_after_v128", "dead_marks"]
    calls = []
    for nm in names:
        for k in range(max(8, args.fuzz // 4)):
            a = simd_lanes_value(rng) + simd_lanes_value(rng)
            calls.append((nm, list(a) + [k if k < 6 else rng.getrandbits(32)]))
    wasm = wat2wasm(SIMD_FLOW, td, "simd_flow")
    types = {nm: (["i64"] * 4 + ["i32"], ["i64", "i64"]) for nm in names}
    sigs = {nm: (5, 2) for nm in names}
    with open(wasm, "rb") as f:
        binary = f.read()
    check_module(tally, "simd", td, "simd_flow", binary, sigs, calls, wasm_interp_oracle(wasm, types), args,
                 native=False, aot=not getattr(args, "simd_no_aot", False), interp_only=True)
    # A v128 export takes and returns (lo, hi) slot pairs on the host side (no oracle: the
    # harness passes scalars only to wasm-interp).
    calls = [("v128_export", [rng.getrandbits(64), rng.getrandbits(64), rng.getrandbits(32)]) for _ in range(8)]
    check_module(tally, "simd", td, "simd_flow_export", binary, {"v128_export": (3, 3)}, calls, None, args,
                 native=False, aot=not getattr(args, "simd_no_aot", False), interp_only=True)


SIMD_FUZZ_HELPERS = """  (func $mk (param i64 i64) (result v128) (i64x2.replace_lane 1 (i64x2.splat (local.get 0)) (local.get 1)))
  (func $c32 (param v128) (result v128)
    (v128.bitselect (local.get 0) (v128.const i32x4 0x7fc00000 0x7fc00000 0x7fc00000 0x7fc00000) (f32x4.eq (local.get 0) (local.get 0))))
  (func $c64 (param v128) (result v128)
    (v128.bitselect (local.get 0) (v128.const i64x2 0x7ff8000000000000 0x7ff8000000000000) (f64x2.eq (local.get 0) (local.get 0))))
"""


def gen_simd_fuzz(rng, fid):
    """A random v128 expression program (params i64 x4, i32; locals v128 x3, i32) -> (i64 i64)."""
    lanewise = [s for s, e in SIMD_T.items() if e["kind"] in ("un", "bin", "tern", "shift")]
    shapes = {"i8x16": (16, "i32"), "i16x8": (8, "i32"), "i32x4": (4, "i32"), "i64x2": (2, "i64"),
              "f32x4": (4, "f32"), "f64x2": (2, "f64")}

    def scalar(ty, depth):
        if ty == "i32":
            return rng.choice(["(local.get 4)", f"(i32.const {rng.getrandbits(32)})",
                               f"(i32x4.extract_lane {rng.randrange(4)} {v128(depth + 1)})",
                               f"(i8x16.extract_lane_s {rng.randrange(16)} {v128(depth + 1)})",
                               f"(i8x16.bitmask {v128(depth + 1)})", f"(i16x8.all_true {v128(depth + 1)})"])
        if ty == "i64":
            return rng.choice(["(local.get 0)", "(local.get 3)", f"(i64x2.extract_lane 1 {v128(depth + 1)})"])
        if ty == "f32":
            return f"(f32.reinterpret_i32 {scalar('i32', depth)})"
        return f"(f64.reinterpret_i64 {scalar('i64', depth)})"

    def wrap(sub, expr):
        fw = simd_float_out(SIMD_T[sub])
        return f"(call $c{fw} {expr})" if fw else expr

    def v128(depth):
        if depth >= 4 or rng.random() < 0.15:
            return rng.choice(["(call $mk (local.get 0) (local.get 1))", "(call $mk (local.get 2) (local.get 3))",
                               "(local.get 5)", "(local.get 6)", "(local.get 7)",
                               f"(v128.const i64x2 {rng.getrandbits(64)} {rng.getrandbits(64)})"])
        r = rng.random()
        if r < 0.55:
            sub = rng.choice(lanewise)
            e = SIMD_T[sub]
            k = e["kind"]
            n = e["name"]
            if k == "un":
                return wrap(sub, f"({n} {v128(depth + 1)})")
            if k == "bin":
                return wrap(sub, f"({n} {v128(depth + 1)} {v128(depth + 1)})")
            if k == "tern":
                return f"({n} {v128(depth + 1)} {v128(depth + 1)} {v128(depth + 1)})"
            return f"({n} {v128(depth + 1)} {scalar('i32', depth + 1)})"
        if r < 0.62:
            sh = rng.choice(list(shapes))
            lanes, ty = shapes[sh]
            return f"({sh}.replace_lane {rng.randrange(lanes)} {v128(depth + 1)} {scalar(ty, depth + 1)})"
        if r < 0.68:
            sh = rng.choice(list(shapes))
            return f"({sh}.splat {scalar(shapes[sh][1], depth + 1)})"
        if r < 0.73:
            idx = " ".join(str(rng.randrange(32)) for _ in range(16))
            return f"(i8x16.shuffle {idx} {v128(depth + 1)} {v128(depth + 1)})"
        if r < 0.80:
            return f"(local.tee {rng.choice([5, 6, 7])} {v128(depth + 1)})"
        if r < 0.86:
            return (f"(if (result v128) {scalar('i32', depth + 1)} (then {v128(depth + 1)}) "
                    f"(else {v128(depth + 1)}))")
        if r < 0.91:
            return f"(block (result v128) {v128(depth + 1)} (br_if 0 (local.get 4)) (drop) {v128(depth + 1)})"
        if r < 0.96:
            return f"(select {v128(depth + 1)} {v128(depth + 1)} {scalar('i32', depth + 1)})"
        return f"(v128.load offset={rng.randrange(64)} (i32.and (local.get 4) (i32.const 255)))"

    body = (f"(local.set 5 {v128(1)}) (local.set 6 {v128(1)}) (local.set 7 {v128(0)})"
            f" (i64x2.extract_lane 0 (local.get 7)) (i64x2.extract_lane 1 (local.get 7))")
    return (f'  (func (export "f{fid}") (param i64 i64 i64 i64 i32) (result i64 i64)'
            f" (local v128 v128 v128)\n    {body})\n")


def suite_simd_fuzz(td, args, tally, rng):
    nf = max(1, args.fuzz)
    data = bytes(rng.getrandbits(8) for _ in range(320))
    wat = ("(module (memory 1)\n  (data (i32.const 0) \"" + "".join(f"\\{x:02x}" for x in data) + "\")\n"
           + SIMD_FUZZ_HELPERS + "".join(gen_simd_fuzz(rng, k) for k in range(nf)) + ")")
    calls = []
    for k in range(nf):
        for _ in range(3):
            a = simd_lanes_value(rng) + simd_lanes_value(rng)
            calls.append((f"f{k}", list(a) + [rng.choice([0, 1, 2, 7, 0x80, M32, rng.getrandbits(32)])]))
    wasm = wat2wasm(wat, td, "simd_fuzz")
    names = [f"f{k}" for k in range(nf)]
    types = {nm: (["i64"] * 4 + ["i32"], ["i64", "i64"]) for nm in names}
    sigs = {nm: (5, 2) for nm in names}
    with open(wasm, "rb") as f:
        binary = f.read()
    check_module(tally, "simd", td, "simd_fuzz", binary, sigs, calls, wasm_interp_oracle(wasm, types), args,
                 native=False, aot=not getattr(args, "simd_no_aot", False), interp_only=True)


def suite_simd(td, args, tally, rng):
    suite_simd_validate(td, tally)
    suite_simd_exec(td, args, tally, rng)
    suite_simd_exec(td, args, tally, rng, canon=False)
    suite_simd_flow(td, args, tally, rng)
    suite_simd_fuzz(td, args, tally, rng)


# ---------------------------------------------------------------------------------------------
# 5. relaxed-simd (0xFD 0x100 .. 0x113), deterministic profile
# ---------------------------------------------------------------------------------------------
#
# The oracle computes each lane in Python. A multiply-add must round twice: the operand pool below
# contains triples on which a fused multiply-add gives a different answer, and the suite checks that
# it really exercised some.

RELAXED = [("i8x16.relaxed_swizzle", 2), ("i32x4.relaxed_trunc_f32x4_s", 1), ("i32x4.relaxed_trunc_f32x4_u", 1),
           ("i32x4.relaxed_trunc_f64x2_s_zero", 1), ("i32x4.relaxed_trunc_f64x2_u_zero", 1),
           ("f32x4.relaxed_madd", 3), ("f32x4.relaxed_nmadd", 3), ("f64x2.relaxed_madd", 3), ("f64x2.relaxed_nmadd", 3),
           ("i8x16.relaxed_laneselect", 3), ("i16x8.relaxed_laneselect", 3), ("i32x4.relaxed_laneselect", 3),
           ("i64x2.relaxed_laneselect", 3), ("f32x4.relaxed_min", 2), ("f32x4.relaxed_max", 2),
           ("f64x2.relaxed_min", 2), ("f64x2.relaxed_max", 2), ("i16x8.relaxed_q15mulr_s", 2),
           ("i16x8.relaxed_dot_i8x16_i7x16_s", 2), ("i32x4.relaxed_dot_i8x16_i7x16_add_s", 3)]
QNAN = {32: 0x7FC00000, 64: 0x7FF8000000000000}


def lanes_of(x, w):
    return [(x >> (i * w)) & ((1 << w) - 1) for i in range(128 // w)]


def pack_lanes(v, w):
    return sum((x & ((1 << w) - 1)) << (i * w) for i, x in enumerate(v))


def sx(x, w):
    return x - (1 << w) if x >> (w - 1) else x


def to_f(b, w):
    return struct.unpack("<f" if w == 32 else "<d", b.to_bytes(w // 8, "little"))[0]


def of_f(x, w):
    if x != x:
        return QNAN[w]
    try:
        return int.from_bytes(struct.pack("<f" if w == 32 else "<d", x), "little")
    except OverflowError:
        return (0x7F800000 if x > 0 else 0xFF800000)


def f_mul(a, b, w):
    # An f32 product is exact in a double, and a double sum of two f32 rounds innocuously.
    return of_f(to_f(a, w) * to_f(b, w), w)


def f_add(a, b, w):
    return of_f(to_f(a, w) + to_f(b, w), w)


def fused(a, b, c, w):
    """Correctly rounded a * b + c of finite operands, or None."""
    x, y, z = (to_f(v, w) for v in (a, b, c))
    if any(v != v or v in (float("inf"), float("-inf")) for v in (x, y, z)):
        return None
    exact = Fraction(x) * Fraction(y) + Fraction(z)
    if exact == 0 or w == 32:
        return None
    try:
        return of_f(float(exact), w)
    except OverflowError:
        return None


def f_minmax(a, b, w, is_max):
    x, y = to_f(a, w), to_f(b, w)
    if x != x or y != y:
        return QNAN[w]
    if x == y:  # only the zeros differ in sign
        return a & b if is_max else a | b
    return (a if x > y else b) if is_max else (a if x < y else b)


def relaxed_oracle(k, a, b, c, stats):
    name = RELAXED[k][0]
    if k == 0:
        src = lanes_of(a, 8)
        return pack_lanes([src[i] if i < 16 else 0 for i in lanes_of(b, 8)], 8)
    if 1 <= k <= 4:
        w = 32 if k <= 2 else 64
        signed = k in (1, 3)
        lo, hi = (-(1 << 31), (1 << 31) - 1) if signed else (0, M32)
        out = []
        for x in lanes_of(a, w):
            f = to_f(x, w)
            out.append(0 if f != f else hi if f >= hi else lo if f <= lo else int(f))
        return pack_lanes(out, 32)
    if 5 <= k <= 8:
        w = 32 if k <= 6 else 64
        sign = 1 << (w - 1)
        out = []
        for x, y, z in zip(lanes_of(a, w), lanes_of(b, w), lanes_of(c, w)):
            if k in (6, 8):
                x ^= sign
            r = f_add(f_mul(x, y, w), z, w)
            g = fused(x, y, z, w)
            stats["fma_differs"] += g is not None and g != r
            out.append(r)
        return pack_lanes(out, w)
    if 9 <= k <= 12:
        return (a & c) | (b & ~c & ((1 << 128) - 1))
    if 13 <= k <= 16:
        w = 32 if k <= 14 else 64
        return pack_lanes([f_minmax(x, y, w, "max" in name) for x, y in zip(lanes_of(a, w), lanes_of(b, w))], w)
    if k == 17:
        return pack_lanes([min((sx(x, 16) * sx(y, 16) + 0x4000) >> 15, 0x7FFF)
                           for x, y in zip(lanes_of(a, 16), lanes_of(b, 16))], 16)
    p = [sx(x, 8) * sx(y, 8) for x, y in zip(lanes_of(a, 8), lanes_of(b, 8))]
    dot = [(p[i] + p[i + 1]) & 0xFFFF for i in range(0, 16, 2)]
    if k == 18:
        return pack_lanes(dot, 16)
    return pack_lanes([sx(dot[2 * i], 16) + sx(dot[2 * i + 1], 16) + z for i, z in enumerate(lanes_of(c, 32))], 32)


def suite_relaxed(td, args, tally, rng):
    funcs, calls = [], []
    for k, (name, n) in enumerate(RELAXED):
        res = f"({name} {' '.join([V_A, V_B, V_C][:n])})"
        fw = {"f32x4": 32, "f64x2": 64}.get(name.split(".")[0])
        out = CANON[fw] if fw else "(local.get 7)"
        funcs.append(f'  (func (export "r{k}") (param i64 i64 i64 i64 i64 i64 i32) (result i64 i64) (local v128)\n'
                     f"    (local.set 7 {res}) (local.set 7 {out})"
                     " (i64x2.extract_lane 0 (local.get 7)) (i64x2.extract_lane 1 (local.get 7)))\n")
        for _ in range(max(40, args.fuzz)):
            v = [simd_lanes_value(rng) for _ in range(3)]
            if 5 <= k <= 8 and rng.random() < 0.6:
                # (1 + e)(1 - e) - 1: a fused multiply-add keeps the e^2 term.
                w = 32 if k <= 6 else 64
                one, ulp = (0x3F800000, 1 << rng.randrange(1, 12)) if w == 32 else (0x3FF << 52, 1 << rng.randrange(1, 26))
                v = [pack_lanes([x] * (128 // w), w) for x in (one + ulp, one - ulp, one | 1 << (w - 1))]
                v = [(x & M64, x >> 64) for x in v]
            calls.append((f"r{k}", [x for p in v for x in p] + [0]))
    stats = {"fma_differs": 0}

    def oracle(fname, a):
        r = relaxed_oracle(int(fname[1:]), a[0] | a[1] << 64, a[2] | a[3] << 64, a[4] | a[5] << 64, stats)
        return False, [r & M64, r >> 64]
    wasm = wat2wasm("(module\n" + "".join(funcs) + ")", td, "relaxed")
    with open(wasm, "rb") as f:
        binary = f.read()
    check_module(tally, "relaxed", td, "relaxed", binary, {f"r{k}": (7, 2) for k in range(len(RELAXED))}, calls, oracle,
                 args, native=False, interp_only=True)
    tally.add("relaxed", stats["fma_differs"] > 0, "relaxed: no operand triple told a fused multiply-add apart")


# ---------------------------------------------------------------------------------------------

SUITES = {"wide": suite_wide, "pages": suite_pages, "hints": suite_hints, "simd": suite_simd, "relaxed": suite_relaxed}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--jit-test", default=os.path.join(REPO, "out", "jit_test"))
    ap.add_argument("--fuzz", type=int, default=100)
    ap.add_argument("--seed", type=int, default=20261216)
    ap.add_argument("--no-aot", action="store_true")
    ap.add_argument("--only", default="")
    ap.add_argument("--json", default="")
    ap.add_argument("--keep", default="")
    args = ap.parse_args()
    tally = Tally()
    rng = random.Random(args.seed)
    only = set(x for x in args.only.split(",") if x)
    td_obj = None
    if args.keep:
        os.makedirs(args.keep, exist_ok=True)
        td = args.keep
    else:
        td_obj = tempfile.TemporaryDirectory()
        td = td_obj.name
    for name, fn in SUITES.items():
        if only and name not in only:
            continue
        fn(td, args, tally, rng)
    print("=== Wasm 3.0 conformance: interpreter == JIT == AOT-C == independent oracle ===")
    total = agree = 0
    for name, s in tally.suites.items():
        print(f"  {name:8s} calls={s['calls']:6d} agree={s['agree']:6d}")
        total += s["calls"]
        agree += s["agree"]
    print(f"  TOTAL    calls={total} agree={agree} disagreements={total - agree}")
    for f in tally.failures:
        print("  " + f)
    if args.json:
        with open(args.json, "w") as f:
            json.dump({"total": total, "agree": agree, "suites": tally.suites, "failures": tally.failures}, f, indent=1)
    sys.exit(0 if total == agree and total > 0 else 1)


if __name__ == "__main__":
    main()
