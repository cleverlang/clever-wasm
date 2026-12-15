#!/usr/bin/env python3
"""Wasm 3.0 conformance: wide-arithmetic, custom-page-sizes, branch-hinting and simd128.

Every call runs in the fuel-metered verified interpreter, the native JIT (`out/jit_test --batch`,
ARM64 by default, `--jit-test out/jit_test_x86_64` on x86_64) and, where the module is AOT-capable,
the AOT-to-C output compiled with clang. All three must agree bit-exactly with each other AND with
an independent Python oracle (big-int 128-bit arithmetic, a lane-by-lane SIMD model), so a bug
shared by every engine (e.g. swapped lo/hi halves) still fails.

  python3 tests/conformance/test_wasm3.py [--jit-test PATH] [--fuzz N] [--seed S] [--no-aot]
                                          [--only wide,pages,hints,simd] [--json OUT]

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


def check_module(tally, suite, td, name, wat, sigs, calls, oracle, args, *, native=True, aot=True):
    """calls: [(export, [args])]; oracle(export, args) -> (trap_bool, [results]) or None (no oracle)."""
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


# ---------------------------------------------------------------------------------------------

SUITES = {"wide": suite_wide}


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
