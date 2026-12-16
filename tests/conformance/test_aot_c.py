#!/usr/bin/env python3
"""AOT-to-C conformance (src/aot_c.clvr): every memory mode against the verified interpreter and V8.

Suites:
  text     the `// C text` comments of src/aot_c.clvr match the packed words they describe,
           and the C quoted by src/aot_c_laws.clvr is part of that text
  traps    loads / stores of every width at the memory edges, unused loads, division, conversion,
           tables, start function, data segments, memory.grow / fill / copy; after every call the
           trap, the result, the globals and a hash of linear memory must match the interpreter
  guard    -DCW_AOT_GUARD_MEM only: repeated traps, call stack exhaustion, traps in threads, host
           calls that trap or re-enter, host SIGSEGV handlers still called, cw_free / re-init
  threads  instances share no state: tables, dropped segments, globals, multi-value results on threads
  imports  function imports (names, duplicates, results), refusal of every other import
  wasm3    tests/conformance/test_wasm3.py (wide arithmetic, 1-byte pages, branch hints, simd128,
           relaxed-simd) re-run with each set of C flags, including the portable SIMD fallback
  ubsan    the traps suite under -fsanitize=undefined

  python3 tests/conformance/test_aot_c.py [--only traps,guard] [--cc clang] [--quick]
  python3 tests/conformance/test_aot_c.py --encode FILE    print the words for new C text

Needs $CLEVER_BIN (or a generated out/aot/cw_interp.c), a C compiler, wat2wasm and node.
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
SRC = os.path.join(REPO, "src/aot_c.clvr")
LAWS = os.path.join(REPO, "src/aot_c_laws.clvr")
GEN = os.path.join(REPO, "out/aot")
MODES = {
    "checked": [],
    "guard": ["-DCW_AOT_GUARD_MEM"],
    "guard-relaxed": ["-DCW_AOT_GUARD_MEM", "-DCW_AOT_RELAXED_TRAPS"],
}
WARN = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-function"]
TRAP_OOB, TRAP_STACK = 4, 6


class Report:
    def __init__(self):
        self.n, self.bad = {}, []

    def check(self, suite, ok, detail=""):
        good, total = self.n.get(suite, (0, 0))
        self.n[suite] = (good + bool(ok), total + 1)
        if not ok:
            self.bad.append(f"[{suite}] {detail}")


def sh(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def must(cmd, **kw):
    r = sh(cmd, **kw)
    if r.returncode:
        raise RuntimeError(f"{' '.join(cmd)}\n{r.stdout[-1500:]}\n{r.stderr[-3000:]}")
    return r


# ---- text tables ----

def pack(b):
    return [int.from_bytes(b[i:i + 8], "little") for i in range(0, len(b), 8)]


def encode(text):
    out = []
    for line in text.splitlines():
        if line:
            w = [f"0x{x:016X}u64" for x in pack((line + "\n").encode("ascii"))]
            out.append("  // " + line.rstrip())
            out += ["  " + ", ".join(w[i:i + 4]) + "," for i in range(0, len(w), 4)]
    return "\n".join(out)


def suite_text(rep):
    lines = open(SRC).read().split("\n")
    word = re.compile(r"0x([0-9A-F]{16})u64")
    call = re.compile(r"coPack\(out, c, 0x([0-9A-Fa-f_]+)u64, (\d)u32\)")
    table = False
    for i, ln in enumerate(lines):
        if re.match(r"const RT_\w+: Array<U64", ln):
            table = True
        elif ln == "]":
            table = False
        s = ln.strip()
        if table and s.startswith("// "):
            j, words = i + 1, []
            while word.search(lines[j]) and not lines[j].strip().startswith("//"):
                words += [int(x, 16) for x in word.findall(lines[j])]
                j += 1
            got = b"".join(x.to_bytes(8, "little") for x in words).replace(b"\0", b"").decode()
            rep.check("text", got == s[3:] + "\n" or got.rstrip() == s[3:].rstrip(), f"line {i + 1}: {got!r}")
        elif not table and re.fullmatch(r'// ("(?:[^"\\]|\\.)*"\s*)+', s) and call.search(lines[i + 1]):
            want = "".join(json.loads(x) for x in re.findall(r'"(?:[^"\\]|\\.)*"', s))
            got, j = "", i + 1
            while len(got) < len(want) and call.search(lines[j]):
                for h, n in call.findall(lines[j]):
                    got += int(h.replace("_", ""), 16).to_bytes(8, "little")[:int(n)].decode()
                j += 1
            rep.check("text", got == want, f"line {i + 1}: {got!r} != {want!r}")
    # Every C line that src/aot_c_laws.clvr reasons about is in the runtime text.
    runtime = "\n".join(ln for ln in lines if ln.startswith("  // "))
    for q in re.findall(r"^// C: (.+)$", open(LAWS).read(), re.M):
        rep.check("text", q in runtime, f"src/aot_c_laws.clvr quotes C that is not emitted: {q}")


# ---- tools ----

# Runs calls on the verified interpreter: "<export> args.." per line -> status, result, globals, memory hash.
INTERP = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cw_interp.h"
static uint64_t hash(const uint8_t *p, uint64_t n) { uint64_t h = 1469598103934665603ull; for (uint64_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull; return h; }
int main(int argc, char **argv) {
  FILE *f = fopen(argv[1], "rb"); if (argc < 2 || !f) return 2;
  static uint8_t wasm[1 << 20]; uint64_t n = fread(wasm, 1, sizeof wasm, f), words = 1 << 18, cap = 1 << 20;
  uint64_t *vm = calloc(words, 8); uint8_t *mem = calloc(cap, 1);
  uint32_t rc = clever_wasm_load(wasm, n, vm, words, mem, cap);
  printf("%u 0 %llu\n", rc, (unsigned long long)hash(mem, vm[5] << 16));
  char line[512];
  while (fgets(line, sizeof line, stdin)) {
    uint64_t a[8] = {0}, r[8] = {0}; uint32_t k = 0; char *t = strtok(line, " \n"), *name = t;
    while ((t = strtok(NULL, " \n"))) a[k++] = strtoull(t, NULL, 0);
    uint32_t fn = clever_wasm_find_export(wasm, n, vm, words, (const uint8_t *)name, strlen(name));
    rc = clever_wasm_call(vm, words, mem, cap, fn, a, k, k, 100000000, r, 8);
    printf("%u %llu %llu\n", rc, (unsigned long long)(rc ? 0 : r[0]), (unsigned long long)hash(mem, vm[5] << 16));
  }
  return 0;
}
"""

AOT_DRIVER = r"""
#include MODC
#include <stdio.h>
#include <stdlib.h>
static uint64_t hash(const uint8_t *p, uint64_t n) { uint64_t h = 1469598103934665603ull; for (uint64_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull; return h; }
int main(void) {
  static cw_ctx_t c; char line[512];
  c.mem_len = 1 << 20;
#ifndef CW_AOT_GUARD_MEM
  c.mem = calloc(c.mem_len, 1);
#endif
  cw_init(&c);
  printf("%u 0 %llu\n", c.trap, (unsigned long long)hash(c.mem, (uint64_t)c.pages << 16));
  while (fgets(line, sizeof line, stdin)) {
    uint64_t a[8] = {0}, r = 0; unsigned k = 0; char *t = strtok(line, " \n"), *name = t;
    while ((t = strtok(NULL, " \n"))) a[k++] = strtoull(t, NULL, 0);
    (void)a; (void)name; c.trap = 0;
    CALLS
    printf("%u %llu %llu\n", c.trap, (unsigned long long)(c.trap ? 0 : r), (unsigned long long)hash(c.mem, (uint64_t)c.pages << 16));
  }
  cw_free(&c);
  return 0;
}
"""


class Tools:
    def __init__(self, td, cc, opt):
        self.td, self.cc, self.opt = td, cc, opt
        os.makedirs(GEN, exist_ok=True)
        gen_c = os.path.join(GEN, "cw_interp.c")
        clvr = [os.path.join(REPO, "src", f) for f in os.listdir(os.path.join(REPO, "src")) if f.endswith(".clvr")]
        clever = os.environ.get("CLEVER_BIN")
        if clever and (not os.path.exists(gen_c) or max(map(os.path.getmtime, clvr)) > os.path.getmtime(gen_c)):
            must([clever, "c", "src/api.clvr", "--require-noabort", "-o", gen_c], cwd=REPO)
            must([clever, "header", "src/api.clvr", "-o", os.path.join(GEN, "cw_interp.h")], cwd=REPO)
        self.obj = os.path.join(td, "cw_interp.o")
        must([cc, "-std=c11", "-O1", "-w", "-c", gen_c, "-o", self.obj])
        self.emit = self.link("emit", open(os.path.join(HERE, "w3_aot_emit.c")).read())
        self.interp = self.link("interp", INTERP)

    def link(self, name, text):
        c, exe = os.path.join(self.td, name + ".c"), os.path.join(self.td, name)
        open(c, "w").write(text)
        must([self.cc, "-std=c11", "-O1", "-w", "-I" + GEN, c, self.obj, "-lm", "-o", exe])
        return exe

    def wasm(self, name, wat):
        p = os.path.join(self.td, name)
        open(p + ".wat", "w").write(wat)
        must(["wat2wasm", p + ".wat", "-o", p + ".wasm"])
        return p + ".wasm"

    def emit_c(self, name, wat):
        """(status, path of the emitted C)"""
        c = os.path.join(self.td, name + ".aot.c")
        r = must([self.emit, self.wasm(name, wat), c])
        return int(re.match(r"status=(\d+)", r.stdout)[1]), c

    def build(self, tag, mod_c, driver, flags):
        src, exe = os.path.join(self.td, tag + ".drv.c"), os.path.join(self.td, tag + ".exe")
        open(src, "w").write(driver)
        must([self.cc, "-std=c11", "-D_GNU_SOURCE", self.opt, "-ffp-contract=off", *WARN, *flags,
              f'-DMODC="{mod_c}"', src, "-lm", "-lpthread", "-o", exe])
        return exe


def exports(wat):
    """{name: parameter count} of `(func (export "name") (param ..)`."""
    out = {}
    for m in re.finditer(r'\(func(?: \$\w+)? \(export "(\w+)"\)((?:\s*\(param[^)]*\))*)', wat):
        out[m[1]] = sum(len([t for t in p.split() if not t.startswith("$")]) for p in re.findall(r"\(param([^)]*)\)", m[2]))
    return out


def differential(rep, tools, suite, name, wat, calls, flags, mode):
    st, c = tools.emit_c(name, wat)
    rep.check(suite, st == 0, f"{name}: emit status {st}")
    if st:
        return
    ifs = "".join(f'if (!strcmp(name, "{e}")) r = cw_exp_{e}(&c{"".join(f", a[{i}]" for i in range(n))});\n' for e, n in exports(wat).items())
    exe = tools.build(f"{name}.{mode}", c, AOT_DRIVER.replace("CALLS", ifs), flags)
    text = "".join(" ".join([e, *map(str, args)]) + "\n" for e, args in calls)
    a = sh([exe], input=text)
    b = sh([tools.interp, os.path.join(tools.td, name + ".wasm")], input=text)
    la, lb = a.stdout.splitlines(), b.stdout.splitlines()
    rep.check(suite, a.returncode == 0 and not a.stderr and len(la) == len(calls) + 1 == len(lb),
              f"{name}/{mode}: exit {a.returncode}, {len(la)} of {len(calls) + 1} lines {a.stderr[:600]}")
    for (e, args), x, y in zip([("<init>", [])] + calls, la, lb):
        rep.check(suite, x == y, f"{name}/{mode} {e}{args}: aot (trap, result, memory) = {x}, interpreter = {y}")


# ---- traps ----

LOADS = [("i32.load", 4), ("i64.load", 8), ("f32.load", 4), ("f64.load", 8), ("i32.load8_s", 1), ("i32.load8_u", 1),
         ("i32.load16_s", 2), ("i32.load16_u", 2), ("i64.load8_s", 1), ("i64.load8_u", 1), ("i64.load16_s", 2),
         ("i64.load16_u", 2), ("i64.load32_s", 4), ("i64.load32_u", 4)]
STORES = [("i32.store", 4), ("i64.store", 8), ("f32.store", 4), ("f64.store", 8), ("i32.store8", 1), ("i32.store16", 2),
          ("i64.store8", 1), ("i64.store16", 2), ("i64.store32", 4)]


def trap_cases():
    u32 = 0xFFFFFFFF
    fns, calls = [], []
    edges = lambda w, off: sorted({(65536 * p - w - off + d) & u32 for p in (1, 2) for d in (-1, 0, 1)} | {0, 1, u32, u32 - w + 1, 0x7FFFFFFF})
    for off in (0, 1, 4096, u32):
        for op, w in LOADS:
            t = op.split(".")[0]
            n = f"{op.replace('.', '_')}_{off}"
            fns.append(f'(func (export "{n}") (param i32) (result {t}) ({op} offset={off} (local.get 0)))')
            calls += [(n, [a]) for a in edges(w, off)]
        for op, w in STORES:
            t = op.split(".")[0]
            n = f"{op.replace('.', '_')}_{off}"
            v = "(local.get 1)" if t == "i64" else {"i32": "(i32.wrap_i64 (local.get 1))", "f32": "(f32.reinterpret_i32 (i32.wrap_i64 (local.get 1)))",
                                                   "f64": "(f64.reinterpret_i64 (local.get 1))"}[t]
            fns.append(f'(func (export "{n}") (param i32 i64) ({op} offset={off} (local.get 0) {v}))')
            calls += [(n, [a, 0x8182838485868788]) for a in edges(w, off)]
        fns.append(f'(func (export "v_{off}") (param i32) (result i64) (i64x2.extract_lane 1 (v128.load offset={off} (local.get 0))))')
        fns.append(f'(func (export "vs_{off}") (param i32) (v128.store offset={off} (local.get 0) (v128.const i64x2 0x1122334455667788 0x99)))')
        calls += [(f, [a]) for f in (f"v_{off}", f"vs_{off}") for a in edges(16, off)]
    yield "edges", "(module (memory 1 3) " + '(data (i32.const 0) "\\81\\82\\83\\84\\85\\86\\87\\88\\89") (data (i32.const 65520) "\\f1\\f2\\f3\\f4\\f5\\f6\\f7\\f8\\f9\\fa\\fb\\fc\\fd\\fe\\ff\\80")' + \
        "\n".join(fns) + ')', calls

    # What is visible after a trap: everything before the trapping access, nothing after it.
    yield "precise", """(module (memory 1 2) (global $g (mut i64) (i64.const 7)) (table 4 funcref) (elem (i32.const 0) $t)
      (type $v (func)) (func $t)
      (func (export "g") (result i64) (global.get $g))
      (func (export "size") (result i32) (memory.size))
      (func (export "unused_load") (param i32) (drop (i32.load (local.get 0))))
      (func (export "unused_load_local") (param i32) (local i32) (local.set 1 (i32.load (local.get 0))))
      (func (export "unused_v128") (param i32) (drop (v128.load (local.get 0))))
      (func (export "unused_loop") (param i32) (local $i i32)
        (loop $l (drop (i64.load (local.get 0))) (local.set 0 (i32.add (local.get 0) (i32.const 8)))
          (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (i32.const 10000)))))
      (func (export "store_then_load") (param i32 i32) (i32.store (local.get 0) (i32.const 0x55)) (global.set $g (i64.const 11))
        (drop (i32.load (local.get 1))) (i32.store (local.get 0) (i32.const 0x66)) (global.set $g (i64.const 12)))
      (func (export "two_stores") (param i32 i32) (i32.store (local.get 0) (i32.const 1)) (i32.store (local.get 1) (i32.const 2))
        (i32.store (local.get 0) (i32.const 3)))
      (func (export "fill_then_load") (param i32 i32) (memory.fill (local.get 0) (i32.const 0xAB) (i32.const 300))
        (drop (i32.load (local.get 1))) (memory.fill (local.get 0) (i32.const 0xCD) (i32.const 300)))
      (func (export "grow_then_load") (param i32) (drop (memory.grow (i32.const 1))) (global.set $g (i64.const 99)) (drop (i32.load (local.get 0))))
      (func (export "store_then_div") (param i32 i32) (result i32) (i32.store (local.get 0) (i32.const 0x77)) (i32.div_s (i32.const -2147483648) (local.get 1)))
      (func (export "store_then_call") (param i32 i32) (i32.store (local.get 0) (i32.const 0x78)) (call_indirect (type $v) (local.get 1)))
      (func (export "copy_loop") (param i32 i32 i32) (local $i i32)
        (loop $l (i32.store8 (i32.add (local.get 0) (local.get $i)) (i32.load8_u (i32.add (local.get 1) (local.get $i))))
          (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (local.get 2)))))
      (data (i32.const 0) "0123456789abcdefghijklmnopqrstuvwxyz"))""", [
        ("unused_load", [65532]), ("unused_load", [65533]), ("unused_load_local", [65536]), ("unused_v128", [65521]), ("unused_v128", [65520]),
        ("unused_loop", [0]), ("store_then_load", [16, 0]), ("g", []), ("store_then_load", [20, 65535]), ("g", []),
        ("two_stores", [24, 65533]), ("two_stores", [24, 28]), ("fill_then_load", [256, 70000]), ("fill_then_load", [256, 4]),
        ("store_then_div", [32, 0xFFFFFFFF]), ("store_then_div", [36, 0]), ("store_then_div", [40, 3]),
        ("store_then_call", [44, 0]), ("store_then_call", [48, 1]), ("store_then_call", [52, 4]),
        ("copy_loop", [65500, 0, 36]), ("copy_loop", [65520, 0, 36]), ("copy_loop", [100, 65520, 36]),
        ("size", []), ("grow_then_load", [131072]), ("size", []), ("g", []), ("unused_load", [131068]), ("unused_load", [131069]),
        ("grow_then_load", [0]), ("size", [])]

    yield "bulk", """(module (memory 1 2) (data $p "passive!") (data (i32.const 8) "active")
      (func (export "fill") (param i32 i32 i32) (memory.fill (local.get 0) (local.get 1) (local.get 2)))
      (func (export "copy") (param i32 i32 i32) (memory.copy (local.get 0) (local.get 1) (local.get 2)))
      (func (export "init") (param i32 i32 i32) (memory.init $p (local.get 0) (local.get 1) (local.get 2)))
      (func (export "drop") (data.drop $p))
      (func (export "grow") (param i32) (result i32) (memory.grow (local.get 0))))""", [
        ("fill", [0, 1, 65536]), ("fill", [1, 2, 65536]), ("fill", [65536, 2, 0]), ("fill", [65537, 2, 0]), ("fill", [0xFFFFFFFF, 2, 0xFFFFFFFF]),
        ("init", [10, 0, 8]), ("init", [10, 1, 8]), ("init", [65530, 0, 8]), ("init", [65528, 0, 8]), ("copy", [12, 10, 8]), ("copy", [8, 10, 8]),
        ("copy", [65530, 0, 7]), ("copy", [0, 65530, 7]), ("copy", [65536, 65536, 0]), ("copy", [65537, 0, 0]),
        ("grow", [0]), ("grow", [2]), ("grow", [0xFFFFFFFF]), ("grow", [1]), ("grow", [1]), ("fill", [65530, 9, 20]), ("copy", [131070, 0, 3]),
        ("drop", []), ("init", [0, 0, 0]), ("init", [0, 0, 1])]

    yield "numeric", """(module (table 3 funcref) (elem (i32.const 0) $a $b) (type $i (func (param i32) (result i32))) (type $l (func (param i64) (result i64)))
      (func $a (type $i) (i32.mul (local.get 0) (i32.const 3))) (func $b (type $l) (local.get 0))
      (func (export "ci") (param i32 i32) (result i32) (call_indirect (type $i) (local.get 0) (local.get 1)))
      (func (export "un") (param i32) (result i32) (if (local.get 0) (then unreachable)) (i32.const 5))
      (func (export "bt") (param i32) (result i32) (block $a (block $b (block $c (br_table $a $b $c $b (local.get 0))) (return (i32.const 10))) (return (i32.const 20))) (i32.const 30))
""" + "\n".join(f'(func (export "{t}_{o}") (param {t} {t}) (result {t}) ({t}.{o} (local.get 0) (local.get 1)))' for t in ("i32", "i64")
                for o in ("div_s", "div_u", "rem_s", "rem_u", "rotl", "rotr", "shl", "shr_s", "shr_u")) + \
        "\n".join(f'(func (export "{i}_{f}_{k}{s}") (param {"i32" if f == "f32" else "i64"}) (result {i}) ({i}.trunc_{k}{f}_{s} ({f}.reinterpret_{"i32" if f == "f32" else "i64"} (local.get 0))))'
                  for i in ("i32", "i64") for f in ("f32", "f64") for k in ("", "sat_") for s in "su") + ")", \
        [("ci", [7, k]) for k in range(5)] + [("un", [0]), ("un", [1])] + [("bt", [k]) for k in (0, 1, 2, 3, 4, 0xFFFFFFFF)] + \
        [(f"i{b}_{o}", [x, y]) for b in (32, 64) for o in ("div_s", "div_u", "rem_s", "rem_u", "rotl", "rotr", "shl", "shr_s", "shr_u")
         for x in (0, 7, 1 << (b - 1), (1 << b) - 1) for y in (0, 1, 3, b - 1, b, b + 1, (1 << b) - 1)] + \
        [(f"{i}_f32_{k}{s}", [x]) for i in ("i32", "i64") for k in ("", "sat_") for s in "su"
         for x in (0, 0x80000000, 0x3F7FFFFF, 0xBF7FFFFF, 0xBF800000, 0x4EFFFFFF, 0x4F000000, 0xCF000000, 0xCF000001, 0x4F7FFFFF, 0x4F800000,
                   0x5EFFFFFF, 0x5F000000, 0xDF000000, 0xDF000001, 0x5F7FFFFF, 0x5F800000, 0x7F800000, 0xFF800000, 0x7FC00000, 0x7FA00000)] + \
        [(f"{i}_f64_{k}{s}", [x]) for i in ("i32", "i64") for k in ("", "sat_") for s in "su"
         for x in (0, 1 << 63, 0xBFEFFFFFFFFFFFFF, 0xBFF0000000000000, 0x41DFFFFFFFFFFFFF, 0x41E0000000000000, 0xC1E0000000000000, 0xC1E00000001FFFFF,
                   0xC1E0000000200000, 0x41EFFFFFFFFFFFFF, 0x41F0000000000000, 0x43DFFFFFFFFFFFFF, 0x43E0000000000000, 0xC3E0000000000000,
                   0xC3E0000000000001, 0x43EFFFFFFFFFFFFF, 0x43F0000000000000, 0x7FF0000000000000, 0x7FF8000000000000)]

    # Multi-value and v128 values through blocks, branches, loops, select, calls and call_indirect.
    yield "values", """(module (memory 1) (table 1 funcref) (elem (i32.const 0) $mix) (type $m (func (param i32 v128 i64) (result v128 i32 v128)))
      (func $mix (type $m) (i32x4.splat (local.get 0)) (i32.wrap_i64 (local.get 2)) (i64x2.add (local.get 1) (i64x2.splat (local.get 2))))
      (func $sum (param v128) (result i64) (i64.xor (i64x2.extract_lane 0 (local.get 0)) (i64x2.extract_lane 1 (local.get 0))))
      (func (export "call") (param i32 i64) (result i64) (local v128 i32)
        (call $mix (local.get 0) (v128.const i32x4 1 2 3 4) (local.get 1)) (local.set 2) (local.set 3)
        (i64.add (call $sum) (i64.add (call $sum (local.get 2)) (i64.extend_i32_u (local.get 3)))))
      (func (export "indirect") (param i32 i64) (result i64) (local v128 i32)
        (call_indirect (type $m) (local.get 0) (v128.const i32x4 9 8 7 6) (local.get 1) (i32.const 0)) (local.set 2) (local.set 3)
        (i64.add (call $sum) (i64.add (call $sum (local.get 2)) (i64.extend_i32_u (local.get 3)))))
      (func (export "br") (param i32) (result i64) (local v128)
        (block $b (result i32 v128) (i32.const 1) (i32.const 2) (v128.const i32x4 5 6 7 8) (br_if $b (local.get 0)) (drop) (drop) (v128.const i32x4 1 1 1 9))
        (local.set 1) (i64.extend_i32_u) (i64.add (call $sum (local.get 1))))
      (func (export "loop") (param i32) (result i64) (v128.const i64x2 1 1)
        (loop $l (param v128) (result v128) (i64x2.add (v128.const i64x2 3 5)) (local.set 0 (i32.sub (local.get 0) (i32.const 1))) (br_if $l (local.get 0)))
        (call $sum))
      (func (export "select") (param i32) (result i64) (call $sum (select (v128.const i64x2 1 2) (v128.const i64x2 4 8) (local.get 0))))
      (func (export "if") (param i32) (result i64) (if (result v128) (local.get 0) (then (v128.const i64x2 1 2)) (else (v128.const i64x2 64 8))) (call $sum)))""", \
        [(f, [x, 0x1_0000_0003]) for f in ("call", "indirect") for x in (0, 5, 0xFFFFFFFF)] + [(f, [x]) for f in ("br", "loop", "select", "if") for x in (1, 2, 77)] + \
        [(f, [0]) for f in ("br", "select", "if")]

    yield "start", """(module (memory 1) (global $g (mut i32) (i32.const 0)) (func $s (i32.store (i32.const 4) (i32.const 42)) (drop (i32.load (i32.const 65533)))) (start $s)
      (func (export "peek") (result i32) (i32.load (i32.const 4))))""", []
    yield "data_oob", '(module (memory 1) (data (i32.const 0) "ok") (data (i32.const 65535) "xx") (func (export "f")))', []


def suite_traps(rep, tools, modes, suite="traps", extra=()):
    for name, wat, calls in trap_cases():
        for mode, flags in modes.items():
            # Relaxed traps: only memory safety and results of non-trapping calls are promised.
            if mode == "guard-relaxed" and name in ("edges", "precise", "start"):
                continue
            differential(rep, tools, suite, name, wat, calls, [*flags, *extra], f"{mode}{'.san' if extra else ''}")


# ---- guard mode ----

GUARD_WAT = """(module (import "env" "boom" (func $boom (param i32) (result i32))) (import "env" "reenter" (func $re (param i32) (result i32)))
  (memory 1 4) (global $g (mut i32) (i32.const 0))
  (func (export "load") (param i32) (result i32) (i32.load (local.get 0)))
  (func (export "store") (param i32 i32) (i32.store (local.get 0) (local.get 1)))
  (func $rec (export "rec") (param i32) (result i32)
    (if (result i32) (local.get 0) (then (i32.add (i32.load (i32.and (local.get 0) (i32.const 1023))) (call $rec (i32.sub (local.get 0) (i32.const 1))))) (else (i32.const 1))))
  (func (export "host") (param i32) (result i32) (global.set $g (i32.add (global.get $g) (i32.const 1))) (i32.add (call $boom (local.get 0)) (i32.const 1)))
  (func (export "nested") (param i32) (result i32) (i32.add (call $re (local.get 0)) (i32.const 1000)))
  (func (export "count") (result i32) (global.get $g))
  (func (export "grow") (param i32) (result i32) (memory.grow (local.get 0))))"""

GUARD_DRIVER = r"""
#include MODC
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { printf("FAIL %d %s\n", __LINE__, #x); } else { puts("ok"); } } while (0)
static int host_hits;
static sigjmp_buf host_jb;
static void host_handler(int s) { (void)s; host_hits++; siglongjmp(host_jb, 1); }
uint64_t cw_import_env_boom(cw_ctx_t *c, uint8_t *m, uint64_t x) { (void)m; if (x == 7) c->trap = 77; return x | 0xDEAD00000000ull; }
uint64_t cw_import_env_reenter(cw_ctx_t *c, uint8_t *m, uint64_t x) {
  (void)m; uint64_t r = cw_exp_load(c, x);
  if (c->trap == 4 && x == 70000) { c->trap = 0; return 5; }  /* the host handles the inner trap */
  return r;
}
static void *worker(void *arg) {
  cw_ctx_t *c = calloc(1, sizeof *c); long bad = 0; (void)arg;
  cw_init(c);
  for (int i = 0; i < 300; i++) {
    c->trap = 0; cw_exp_load(c, 65536u + (unsigned)i); bad += c->trap != 4;
    c->trap = 0; bad += cw_exp_load(c, 0) != 0 || c->trap;
  }
  c->trap = 0; cw_exp_rec(c, 0xFFFFFFFFu); bad += c->trap != 6;
  c->trap = 0; cw_exp_rec(c, 0xFFFFFFFFu); bad += c->trap != 6;
  cw_free(c); free(c);
  return (void *)bad;
}
int main(void) {
  static cw_ctx_t c, d;
  signal(SIGSEGV, host_handler); signal(SIGBUS, host_handler);
  cw_init(&c); CHECK(c.trap == 0); cw_init(&d); CHECK(d.trap == 0);
  for (int i = 0; i < 3; i++) {
    c.trap = 0; cw_exp_load(&c, 0xFFFFFFFFu); CHECK(c.trap == 4);
    c.trap = 0; cw_exp_store(&c, 65533, 1); CHECK(c.trap == 4);
    c.trap = 0; cw_exp_rec(&c, 0xFFFFFFFFu); CHECK(c.trap == 6);
    c.trap = 0; CHECK(cw_exp_rec(&c, 100) == 1 && c.trap == 0);
  }
  /* a fault that is not the guest's reaches the handler the host had installed */
  if (!sigsetjmp(host_jb, 1)) { int *volatile bad_ptr = (int *)16; *bad_ptr = 1; }
  CHECK(host_hits == 1);
  c.trap = 0; CHECK(cw_exp_host(&c, 3) == 4 && c.trap == 0);
  cw_exp_host(&c, 7); CHECK(c.trap == 77);
  c.trap = 0; CHECK(cw_exp_count(&c) == 2);
  CHECK(cw_exp_nested(&c, 0) == 1000 && c.trap == 0);
  CHECK(cw_exp_nested(&c, 70000) == 1005 && c.trap == 0);
  cw_exp_nested(&c, 70001); CHECK(c.trap == 4);
  c.trap = 0; CHECK(cw_exp_grow(&c, 1) == 1); CHECK(cw_exp_load(&c, 70000) == 0 && c.trap == 0);
  cw_exp_store(&c, 70000, 5); CHECK(cw_exp_load(&c, 70000) == 5);
  cw_exp_load(&d, 70000); CHECK(d.trap == 4);          /* instances are isolated */
  cw_init(&c); CHECK(c.trap == 0 && c.pages == 1);      /* re-initialisation clears memory */
  CHECK(cw_exp_grow(&c, 1) == 1 && cw_exp_load(&c, 70000) == 0 && c.trap == 0);
  cw_free(&c); CHECK(c.mem == 0); cw_free(&d);
  c.mem_len = 65536; cw_init(&c); CHECK(c.trap == 0 && cw_exp_grow(&c, 1) == 0xFFFFFFFFu); cw_free(&c);
  c.mem_len = 100; cw_init(&c); CHECK(c.trap == 23); cw_free(&c);
  pthread_t t[4]; void *r; long bad = 0;
  for (int i = 0; i < 4; i++) pthread_create(&t[i], 0, worker, 0);
  for (int i = 0; i < 4; i++) { pthread_join(t[i], &r); bad += (long)r; }
  CHECK(bad == 0);
  return 0;
}
"""


def big_frame_wat(n=1000):
    """Recursion whose frame holds n live i64 values (8 KB): larger than a 4 KiB guard page."""
    gets = "".join(f"(local.set {i} (i64.load (i32.const {8 * i})))" for i in range(1, n))
    adds = "".join(f"(local.set 0 (i64.add (i64.rotl (local.get 0) (i64.const 3)) (local.get {i})))" for i in range(1, n))
    return f"""(module (memory 1) (func $r (export "r") (param i64) (result i64) (local {"i64 " * (n - 1)}) {gets}
      (if (i64.ne (local.get 0) (i64.const 0)) (then (local.set 0 (call $r (i64.sub (local.get 0) (i64.const 1)))))) {adds} (local.get 0)))"""


BIG_FRAME_DRIVER = r"""
#include MODC
#include <stdio.h>
static void *run(void *a) {
  static __thread cw_ctx_t c; (void)a;
  cw_init(&c);
  for (int i = 0; i < 2; i++) { c.trap = 0; cw_exp_r(&c, 1000000); if (c.trap != 6) puts("FAIL: no stack trap"); }
  c.trap = 0; cw_exp_r(&c, 2); puts(c.trap ? "FAIL: unusable after the trap" : "ok");
  cw_free(&c); return 0;
}
int main(void) { pthread_t t; run(0); if (pthread_create(&t, 0, run, 0)) return 1; pthread_join(t, 0); return 0; }
"""


THREADS_WAT = """(module (memory 1) (func $p (param i64) (result i64 i64 i64) (local.get 0) (i64.add (local.get 0) (i64.const 1)) (i64.add (local.get 0) (i64.const 2)))
  (table 1 funcref) (elem (i32.const 0) $p) (type $t (func (param i64) (result i64 i64 i64)))
  (func (export "f") (param i64) (result i64) (local i64 i64) (call_indirect (type $t) (local.get 0) (i32.const 0)) (local.set 1) (local.set 2) (drop)
    (i64.sub (i64.add (local.get 1) (local.get 2)) (i64.mul (i64.const 2) (local.get 0)))))"""

THREADS_DRIVER = r"""
#include MODC
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
static void *run(void *arg) {
  cw_ctx_t *c = calloc(1, sizeof *c); uint64_t bad = 0, k = (uint64_t)(uintptr_t)arg;
#ifndef CW_AOT_GUARD_MEM
  c->mem_len = 65536; c->mem = calloc(65536, 1);
#endif
  cw_init(c);
  for (uint64_t i = 0; i < 2000000; i++) bad += cw_exp_f(c, k * 1000000007u + i) != 3;
  cw_free(c); free(c);
  return (void *)(uintptr_t)bad;
}
int main(void) {
  pthread_t t[4]; void *r; uint64_t bad = 0;
  for (uintptr_t i = 0; i < 4; i++) if (pthread_create(&t[i], 0, run, (void *)(i + 1))) return 1;
  for (int i = 0; i < 4; i++) { pthread_join(t[i], &r); bad += (uintptr_t)r; }
  printf("%llu\n", (unsigned long long)bad);
  return 0;
}
"""


INSTANCES_WAT = """(module (memory 1) (type $t (func (result i32))) (table 2 funcref) (elem (i32.const 0) $one) (elem declare func $two)
  (func $one (result i32) (i32.const 1)) (func $two (result i32) (i32.const 2)) (data $d "\\2a") (global $g (mut i32) (i32.const 7))
  (func (export "swap") (table.set (i32.const 0) (ref.func $two)) (global.set $g (i32.const 8)) (data.drop $d))
  (func (export "call") (param i32) (result i32) (call_indirect (type $t) (local.get 0)))
  (func (export "data") (result i32) (memory.init $d (i32.const 0) (i32.const 0) (i32.const 1)) (i32.load8_u (i32.const 0)))
  (func (export "glob") (result i32) (global.get $g)))"""

INSTANCES_DRIVER = r"""
#include MODC
#include <stdio.h>
#define CHECK(x) puts((x) ? "ok" : "FAIL: " #x)
static cw_ctx_t a, b;
int main(void) {
#ifndef CW_AOT_GUARD_MEM
  static uint8_t m[2][65536];
  a.mem = m[0]; b.mem = m[1]; a.mem_len = b.mem_len = 65536;
#endif
  cw_init(&a); cw_exp_swap(&a); CHECK(a.trap == 0);
  cw_init(&b);                                          /* a later instance does not reset an earlier one */
  CHECK(cw_exp_call(&a, 0) == 2 && cw_exp_glob(&a) == 8 && a.trap == 0);
  CHECK(cw_exp_call(&b, 0) == 1 && cw_exp_glob(&b) == 7 && cw_exp_data(&b) == 42 && b.trap == 0);
  cw_exp_data(&a); CHECK(a.trap == 4);
  cw_exp_swap(&b); cw_init(&a);
  CHECK(cw_exp_call(&b, 0) == 2 && cw_exp_call(&a, 0) == 1 && cw_exp_data(&a) == 42);
  cw_exp_call(&a, 1); CHECK(a.trap == 9); a.trap = 0; cw_exp_call(&a, 2); CHECK(a.trap == 8);
  cw_free(&a); cw_free(&b);
  return 0;
}
"""


def suite_threads(rep, tools):
    """Instances share nothing, on one thread or several; -O0 keeps the multi-value calls from being inlined."""
    st, c = tools.emit_c("instances", INSTANCES_WAT)
    rep.check("threads", st == 0, f"instances: emit status {st}")
    for mode in MODES if st == 0 else ():
        r = sh([tools.build(f"instances.{mode}", c, INSTANCES_DRIVER, MODES[mode])], timeout=120)
        rep.check("threads", r.returncode == 0 and r.stdout == "ok\n" * 7, f"instances, {mode}: exit {r.returncode} {r.stdout!r}")
    for size in (0, 1):  # the smallest tables
        st, c = tools.emit_c(f"table{size}", f'(module (table {size} funcref) (func (export "f") (param i32) (call_indirect (local.get 0))))')
        main = f'#include MODC\nstatic cw_ctx_t c;\nint main(void) {{ cw_init(&c); cw_exp_f(&c, 0); return c.trap != {9 if size else 8}; }}\n'
        ok = st == 0 and sh([tools.build(f"table{size}", c, main, [])], timeout=120).returncode == 0
        rep.check("threads", ok, f"table of {size}: emit status {st}")
    st, c = tools.emit_c("threads", THREADS_WAT)
    rep.check("threads", st == 0, f"emit status {st}")
    for mode in ("checked", "guard") if st == 0 else ():
        r = sh([tools.build(f"threads.{mode}", c, THREADS_DRIVER, [*MODES[mode], "-O0"])], timeout=120)
        rep.check("threads", r.returncode == 0 and r.stdout == "0\n", f"{mode}: {r.stdout.strip()} wrong results, exit {r.returncode}")


def suite_guard(rep, tools):
    st, c = tools.emit_c("frame", big_frame_wat())
    rep.check("guard", st == 0, f"big frame: emit status {st}")
    if st == 0:
        exe = tools.build("frame.guard", c, BIG_FRAME_DRIVER, [*MODES["guard"], *([] if sys.platform == "darwin" else ["-fstack-clash-protection"])])
        r = sh([exe], timeout=120)
        rep.check("guard", r.returncode == 0 and r.stdout == "ok\nok\n", f"big frame: exit {r.returncode} {r.stdout!r}")
    st, c = tools.emit_c("guard", GUARD_WAT)
    rep.check("guard", st == 0, f"emit status {st}")
    if st:
        return
    for mode in ("guard", "guard-relaxed"):
        # -Winfinite-recursion / tail-call elimination must not remove the recursion under test
        exe = tools.build(f"guard.{mode}", c, GUARD_DRIVER, MODES[mode])
        r = sh([exe], timeout=120)
        rep.check("guard", r.returncode == 0, f"{mode}: exit {r.returncode} {r.stderr[:500]}")
        for k, line in enumerate(r.stdout.splitlines()):
            # Without precise traps an unused load may be removed, so the OOB load checks do not apply.
            rep.check("guard", line == "ok" or (mode == "guard-relaxed" and "trap == 4" in line), f"{mode} #{k}: {line}")


# ---- imports ----

def suite_imports(rep, tools):
    wat = """(module (import "a-b" "c" (func $x (param i32 i64) (result i64))) (import "a_b" "c" (func $y (result i32)))
      (import "e" "nop" (func $n)) (table 2 funcref) (elem (i32.const 0) $y $n) (type $i (func (result i32)))
      (memory 1) (func (export "f") (param i32) (result i64) (call $n) (i64.add (call $x (local.get 0) (i64.const -1)) (i64.extend_i32_u (call $y))))
      (func (export "g") (result i32) (call_indirect (type $i) (i32.const 0))) (export "re" (func $y)))"""
    st, c = tools.emit_c("imports", wat)
    rep.check("imports", st == 0, f"emit status {st}")
    if st:
        return
    drv = r"""
#include MODC
#include <stdio.h>
#include <stdlib.h>
static int nops;
uint64_t cw_import_a_b_c(cw_ctx_t *c, uint8_t *m, uint64_t a, uint64_t b) { (void)c; m[0] = 9; return a + b; }
uint64_t cw_import_a_b_c_1(cw_ctx_t *c, uint8_t *m) { (void)c; (void)m; return 0xFFFFFFFF00000005ull; }
uint64_t cw_import_e_nop(cw_ctx_t *c, uint8_t *m) { (void)c; (void)m; nops++; return 123; }
int main(void) {
  static cw_ctx_t c;
#ifndef CW_AOT_GUARD_MEM
  c.mem_len = 65536; c.mem = calloc(65536, 1);
#endif
  cw_init(&c);
  printf("%llu ", (unsigned long long)cw_exp_f(&c, 10)); printf("%llu ", (unsigned long long)cw_exp_g(&c));
  printf("%llu %d %d %u\n", (unsigned long long)cw_exp_re(&c), nops, c.mem[0], c.trap);
  return 0;
}
"""
    for mode, flags in MODES.items():
        r = sh([tools.build(f"imports.{mode}", c, drv, flags)])
        rep.check("imports", r.stdout == "14 5 5 1 9 0\n", f"{mode}: {r.stdout!r}")
    for k, imp in enumerate(['(import "e" "m" (memory 1))', '(import "e" "t" (table 1 funcref))', '(import "e" "g" (global i32))',
                             '(import "e" "f" (func (result i32 i32)))', '(import "e" "f" (func (result v128)))']):
        st, _ = tools.emit_c(f"refuse{k}", f"(module {imp})")
        rep.check("imports", st == 24, f"{imp}: status {st}, expected 24 (unsupported)")


# ---- Wasm 3.0 suite under other C flags ----

def suite_wasm3(rep, tools, quick):
    import test_wasm3
    jit = os.path.join(REPO, "out/jit_test")
    if not os.path.exists(jit):
        rep.check("wasm3", False, "out/jit_test is missing: run tools/build_jit_bin.sh")
        return
    real = subprocess.run
    modes = {"guard": MODES["guard"], "generic-simd": ["-DCW_AOT_GENERIC_SIMD"],
             "guard+generic-simd": [*MODES["guard"], "-DCW_AOT_GENERIC_SIMD"], "checked": []}
    for mode, flags in modes.items():
        def patched(cmd, *a, **kw):
            if cmd[0] == "clang" and "-ffp-contract=off" in cmd:
                cmd = [tools.cc, *cmd[1:], "-D_GNU_SOURCE", *flags]
            return real(cmd, *a, **kw)
        test_wasm3.subprocess.run, test_wasm3.AOT_EMIT = patched, tools.emit
        out = os.path.join(tools.td, f"w3.{mode}.json")
        argv, sys.argv = sys.argv, ["test_wasm3.py", "--json", out, "--seed", "5", *(["--fuzz", "2"] if quick else [])]
        stdout, sys.stdout = sys.stdout, open(os.path.join(tools.td, "w3.log"), "w")
        try:
            test_wasm3.main()
            code = 0
        except SystemExit as e:
            code = e.code or 0
        finally:
            sys.stdout.close()
            sys.stdout, sys.argv, subprocess.run = stdout, argv, real
        log = open(os.path.join(tools.td, "w3.log")).read()
        rep.check("wasm3", code == 0, f"{mode}: exit {code}\n{log[-2500:]}")
        print(f"  wasm3 {mode}: exit {code}; {log.strip().splitlines()[-1] if log.strip() else ''}", flush=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--only", default="text,traps,guard,threads,imports,ubsan,wasm3")
    ap.add_argument("--cc", default="clang")
    ap.add_argument("--opt", default="-O3")
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--keep")
    ap.add_argument("--encode")
    a = ap.parse_args()
    if a.encode:
        print(encode(open(a.encode).read()))
        return 0
    only, rep = a.only.split(","), Report()
    with tempfile.TemporaryDirectory() as tmp:
        td = os.path.abspath(a.keep) if a.keep else tmp
        os.makedirs(td, exist_ok=True)
        if "text" in only:
            suite_text(rep)
        if set(only) != {"text"}:
            tools = Tools(td, a.cc, a.opt)
            if "traps" in only:
                suite_traps(rep, tools, MODES)
            if "guard" in only:
                suite_guard(rep, tools)
            if "threads" in only:
                suite_threads(rep, tools)
            if "imports" in only:
                suite_imports(rep, tools)
            if "ubsan" in only:
                suite_traps(rep, tools, {"checked": []}, "ubsan", ["-fsanitize=undefined", "-fno-sanitize-recover=undefined"])
            if "wasm3" in only:
                suite_wasm3(rep, tools, a.quick)
    for s, (good, total) in rep.n.items():
        print(f"{s:8} {good}/{total}")
    for b in rep.bad[:40]:
        print("FAIL", b)
    print("ALL AOT-C CHECKS PASSED" if not rep.bad else f"{len(rep.bad)} FAILURES")
    return 1 if rep.bad else 0


if __name__ == "__main__":
    sys.exit(main())
