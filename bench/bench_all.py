#!/usr/bin/env python3
"""Honest Benchmark Suite for `clever-wasm` vs Rust `wasmi` (interpreter) & `wasmtime` (Cranelift JIT).

Measures:
  1. Module parse + full validation latency on Small (fib), Medium (sha256), and Large (`dist/clever_wasm.wasm`, 209 KB).
  2. Execution latency across 7 real algorithmic Wasm 2.0 workloads:
     fib(28), sieve(50000), sha256(16 blocks), crc32(16384), quicksort(4096), memscan(65536), bsearch(16384x2000).
  3. Compares 4 engines on identical `.wasm` binaries and asserts 100% bit-exact outputs:
     - clever-wasm Interpreter (fuel-metered, zero-trap, zero-heap C11, clang -O3)
     - clever-wasm AOT-C (emitted by clever_wasm_aot_emit_c, clang -O3)
     - Rust wasmi 0.40 (interpreter, --release fat LTO)
     - Rust wasmtime 28 (Cranelift JIT, --release fat LTO)

Saves raw machine-readable JSON + text logs to `bench/results/`.
"""
import json
import os
import platform
import subprocess
import sys
import tempfile
import time

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
RESULTS_DIR = os.path.join(REPO, "bench", "results")
RUST_BIN = os.path.join(REPO, "bench", "rust_runner", "target", "release", "wasm_ref_bench")
CW_CLI = os.path.join(REPO, "out_cw_cli")
CW_BENCH = os.path.join(REPO, "out_cw_bench")


def parse_kv(s):
    d = {}
    for tok in s.strip().split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            d[k] = v
    return d


def wat2wasm(wat, path):
    wat_p = path + ".wat"
    with open(wat_p, "w") as f:
        f.write(wat)
    subprocess.run(["wat2wasm", wat_p, "-o", path], check=True)


WORKLOADS = [
    ("fib", "fib", [28], 15, """(module
      (func $fib (export "fib") (param $n i32) (result i32)
        (if (result i32) (i32.lt_s (local.get $n) (i32.const 2))
          (then (local.get $n))
          (else
            (i32.add
              (call $fib (i32.sub (local.get $n) (i32.const 1)))
              (call $fib (i32.sub (local.get $n) (i32.const 2)))))))
    )"""),

    ("sieve", "sieve", [50000], 25, """(module
      (memory 1)
      (func (export "sieve") (param $n i32) (result i32)
        (local $i i32) (local $j i32) (local $cnt i32)
        (local.set $i (i32.const 0))
        (block $zd (loop $zl
          (br_if $zd (i32.ge_u (local.get $i) (local.get $n)))
          (i32.store8 (local.get $i) (i32.const 0))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $zl)))
        (local.set $i (i32.const 2))
        (block $done (loop $outer
          (br_if $done (i32.ge_u (local.get $i) (local.get $n)))
          (if (i32.eqz (i32.load8_u (local.get $i)))
            (then
              (local.set $cnt (i32.add (local.get $cnt) (i32.const 1)))
              (local.set $j (i32.mul (local.get $i) (local.get $i)))
              (block $id (loop $inner
                (br_if $id (i32.ge_u (local.get $j) (local.get $n)))
                (i32.store8 (local.get $j) (i32.const 1))
                (local.set $j (i32.add (local.get $j) (local.get $i)))
                (br $inner)))))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $outer)))
        (local.get $cnt))
    )"""),

    # Full FIPS 180-4 SHA-256 compression iterated N blocks in Wasm!
    ("sha256", "sha256_blocks", [64], 25, """(module
      (memory 1)
      (data (i32.const 0)
        "\\98\\2f\\8a\\42\\91\\44\\37\\71\\cf\\fb\\c0\\b5\\a5\\db\\b5\\e9"
        "\\5b\\c2\\56\\39\\f1\\11\\f1\\59\\a4\\82\\3f\\92\\d5\\5e\\1c\\ab"
        "\\98\\aa\\07\\d8\\01\\5b\\83\\12\\be\\85\\31\\24\\c3\\7d\\0c\\55"
        "\\74\\5d\\be\\72\\fe\\b1\\de\\80\\a7\\06\\dc\\9b\\74\\f1\\9b\\c1"
        "\\c1\\69\\9b\\e4\\86\\47\\be\\ef\\c6\\9d\\c1\\0f\\cc\\a1\\0c\\24"
        "\\6f\\2c\\e9\\2d\\aa\\84\\74\\4a\\dc\\a9\\b0\\5c\\da\\88\\f9\\76"
        "\\52\\51\\3e\\98\\6d\\c6\\31\\a8\\c8\\27\\03\\b0\\c7\\7f\\59\\bf"
        "\\f3\\0b\\e0\\c6\\47\\91\\a7\\d5\\51\\63\\ca\\06\\67\\29\\29\\14"
        "\\85\\0a\\b7\\27\\38\\21\\1b\\2e\\fc\\6d\\2c\\4d\\13\\0d\\38\\53"
        "\\54\\73\\0a\\65\\bb\\0a\\6a\\76\\2e\\c9\\c2\\81\\85\\2c\\72\\92"
        "\\a1\\e8\\bf\\a2\\4b\\66\\1a\\a8\\70\\8b\\4b\\c2\\a3\\51\\6c\\c7"
        "\\19\\e8\\92\\d1\\24\\06\\99\\d6\\85\\35\\0e\\f4\\70\\a0\\6a\\10"
        "\\16\\c1\\a4\\19\\08\\6c\\37\\1e\\4c\\77\\48\\27\\b5\\bc\\b0\\34"
        "\\b3\\0c\\1c\\39\\4a\\aa\\d8\\4e\\4f\\ca\\9c\\5b\\f3\\6f\\2e\\68"
        "\\ee\\82\\8f\\74\\6f\\63\\a5\\78\\14\\78\\c8\\84\\08\\02\\c7\\8c"
        "\\fa\\ff\\be\\90\\eb\\6c\\50\\a4\\f7\\a3\\f9\\be\\f2\\78\\71\\c6")
      (func (export "sha256_blocks") (param $blocks i32) (result i32)
        (local $h0 i32) (local $h1 i32) (local $h2 i32) (local $h3 i32)
        (local $h4 i32) (local $h5 i32) (local $h6 i32) (local $h7 i32)
        (local $a i32) (local $b i32) (local $c i32) (local $d i32)
        (local $e i32) (local $f i32) (local $g i32) (local $h i32)
        (local $blk i32) (local $i i32) (local $w i32) (local $s0 i32) (local $s1 i32)
        (local $t1 i32) (local $t2 i32)
        (local.set $h0 (i32.const 0x6a09e667)) (local.set $h1 (i32.const 0xbb67ae85))
        (local.set $h2 (i32.const 0x3c6ef372)) (local.set $h3 (i32.const 0xa54ff53a))
        (local.set $h4 (i32.const 0x510e527f)) (local.set $h5 (i32.const 0x9b05688c))
        (local.set $h6 (i32.const 0x1f83d9ab)) (local.set $h7 (i32.const 0x5be0cd19))
        (local.set $blk (i32.const 0))
        (block $bd (loop $bl
          (br_if $bd (i32.ge_u (local.get $blk) (local.get $blocks)))
          ;; Fill W[0..15] at offset 512
          (local.set $i (i32.const 0))
          (block $wd0 (loop $wl0
            (br_if $wd0 (i32.ge_u (local.get $i) (i32.const 16)))
            (i32.store offset=512 (i32.shl (local.get $i) (i32.const 2))
              (i32.xor (i32.mul (i32.add (local.get $blk) (local.get $i)) (i32.const 0x9e3779b9)) (local.get $h0)))
            (local.set $i (i32.add (local.get $i) (i32.const 1)))
            (br $wl0)))
          ;; Expand W[16..63]
          (local.set $i (i32.const 16))
          (block $wd1 (loop $wl1
            (br_if $wd1 (i32.ge_u (local.get $i) (i32.const 64)))
            (local.set $w (i32.load offset=512 (i32.shl (i32.sub (local.get $i) (i32.const 15)) (i32.const 2))))
            (local.set $s0 (i32.xor (i32.xor (i32.rotr (local.get $w) (i32.const 7)) (i32.rotr (local.get $w) (i32.const 18))) (i32.shr_u (local.get $w) (i32.const 3))))
            (local.set $w (i32.load offset=512 (i32.shl (i32.sub (local.get $i) (i32.const 2)) (i32.const 2))))
            (local.set $s1 (i32.xor (i32.xor (i32.rotr (local.get $w) (i32.const 17)) (i32.rotr (local.get $w) (i32.const 19))) (i32.shr_u (local.get $w) (i32.const 10))))
            (i32.store offset=512 (i32.shl (local.get $i) (i32.const 2))
              (i32.add (i32.add (i32.load offset=512 (i32.shl (i32.sub (local.get $i) (i32.const 16)) (i32.const 2))) (local.get $s0))
                       (i32.add (i32.load offset=512 (i32.shl (i32.sub (local.get $i) (i32.const 7)) (i32.const 2))) (local.get $s1))))
            (local.set $i (i32.add (local.get $i) (i32.const 1)))
            (br $wl1)))
          (local.set $a (local.get $h0)) (local.set $b (local.get $h1))
          (local.set $c (local.get $h2)) (local.set $d (local.get $h3))
          (local.set $e (local.get $h4)) (local.set $f (local.get $h5))
          (local.set $g (local.get $h6)) (local.set $h (local.get $h7))
          (local.set $i (i32.const 0))
          (block $rd (loop $rl
            (br_if $rd (i32.ge_u (local.get $i) (i32.const 64)))
            (local.set $s1 (i32.xor (i32.xor (i32.rotr (local.get $e) (i32.const 6)) (i32.rotr (local.get $e) (i32.const 11))) (i32.rotr (local.get $e) (i32.const 25))))
            (local.set $t1 (i32.add (i32.add (local.get $h) (local.get $s1))
              (i32.add (i32.xor (i32.and (local.get $e) (local.get $f)) (i32.and (i32.xor (local.get $e) (i32.const -1)) (local.get $g)))
                (i32.add (i32.load (i32.shl (local.get $i) (i32.const 2))) (i32.load offset=512 (i32.shl (local.get $i) (i32.const 2)))))))
            (local.set $s0 (i32.xor (i32.xor (i32.rotr (local.get $a) (i32.const 2)) (i32.rotr (local.get $a) (i32.const 13))) (i32.rotr (local.get $a) (i32.const 22))))
            (local.set $t2 (i32.add (local.get $s0) (i32.xor (i32.xor (i32.and (local.get $a) (local.get $b)) (i32.and (local.get $a) (local.get $c))) (i32.and (local.get $b) (local.get $c)))))
            (local.set $h (local.get $g)) (local.set $g (local.get $f)) (local.set $f (local.get $e))
            (local.set $e (i32.add (local.get $d) (local.get $t1)))
            (local.set $d (local.get $c)) (local.set $c (local.get $b)) (local.set $b (local.get $a))
            (local.set $a (i32.add (local.get $t1) (local.get $t2)))
            (local.set $i (i32.add (local.get $i) (i32.const 1)))
            (br $rl)))
          (local.set $h0 (i32.add (local.get $h0) (local.get $a))) (local.set $h1 (i32.add (local.get $h1) (local.get $b)))
          (local.set $h2 (i32.add (local.get $h2) (local.get $c))) (local.set $h3 (i32.add (local.get $h3) (local.get $d)))
          (local.set $h4 (i32.add (local.get $h4) (local.get $e))) (local.set $h5 (i32.add (local.get $h5) (local.get $f)))
          (local.set $h6 (i32.add (local.get $h6) (local.get $g))) (local.set $h7 (i32.add (local.get $h7) (local.get $h)))
          (local.set $blk (i32.add (local.get $blk) (i32.const 1)))
          (br $bl)))
        (i32.xor (local.get $h0) (local.get $h7)))
    )"""),

    ("crc32", "crc32_bench", [16384], 25, """(module
      (memory 1)
      (func (export "crc32_bench") (param $len i32) (result i32)
        (local $i i32) (local $crc i32) (local $k i32)
        (local.set $i (i32.const 0))
        (block $f0 (loop $l0
          (br_if $f0 (i32.ge_u (local.get $i) (local.get $len)))
          (i32.store8 (local.get $i) (i32.and (i32.add (i32.mul (local.get $i) (i32.const 37)) (i32.const 13)) (i32.const 255)))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l0)))
        (local.set $crc (i32.const -1))
        (local.set $i (i32.const 0))
        (block $d1 (loop $l1
          (br_if $d1 (i32.ge_u (local.get $i) (local.get $len)))
          (local.set $crc (i32.xor (local.get $crc) (i32.load8_u (local.get $i))))
          (local.set $k (i32.const 0))
          (block $d2 (loop $l2
            (br_if $d2 (i32.ge_u (local.get $k) (i32.const 8)))
            (if (i32.and (local.get $crc) (i32.const 1))
              (then (local.set $crc (i32.xor (i32.shr_u (local.get $crc) (i32.const 1)) (i32.const 0xEDB88320))))
              (else (local.set $crc (i32.shr_u (local.get $crc) (i32.const 1)))))
            (local.set $k (i32.add (local.get $k) (i32.const 1)))
            (br $l2)))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l1)))
        (i32.xor (local.get $crc) (i32.const -1)))
    )"""),

    ("quicksort", "qsort_bench", [4096], 25, """(module
      (memory 1)
      (func $qs (param $lo i32) (param $hi i32)
        (local $i i32) (local $j i32) (local $piv i32) (local $tmp i32)
        (if (i32.ge_s (local.get $lo) (local.get $hi)) (then (return)))
        (local.set $piv (i32.load (i32.shl (i32.shr_s (i32.add (local.get $lo) (local.get $hi)) (i32.const 1)) (i32.const 2))))
        (local.set $i (local.get $lo))
        (local.set $j (local.get $hi))
        (block $pd (loop $pl
          (block $id (loop $il
            (br_if $id (i32.ge_s (i32.load (i32.shl (local.get $i) (i32.const 2))) (local.get $piv)))
            (local.set $i (i32.add (local.get $i) (i32.const 1)))
            (br $il)))
          (block $jd (loop $jl
            (br_if $jd (i32.le_s (i32.load (i32.shl (local.get $j) (i32.const 2))) (local.get $piv)))
            (local.set $j (i32.sub (local.get $j) (i32.const 1)))
            (br $jl)))
          (if (i32.le_s (local.get $i) (local.get $j))
            (then
              (local.set $tmp (i32.load (i32.shl (local.get $i) (i32.const 2))))
              (i32.store (i32.shl (local.get $i) (i32.const 2)) (i32.load (i32.shl (local.get $j) (i32.const 2))))
              (i32.store (i32.shl (local.get $j) (i32.const 2)) (local.get $tmp))
              (local.set $i (i32.add (local.get $i) (i32.const 1)))
              (local.set $j (i32.sub (local.get $j) (i32.const 1)))))
          (br_if $pl (i32.le_s (local.get $i) (local.get $j)))))
        (if (i32.lt_s (local.get $lo) (local.get $j)) (then (call $qs (local.get $lo) (local.get $j))))
        (if (i32.lt_s (local.get $i) (local.get $hi)) (then (call $qs (local.get $i) (local.get $hi)))))
      (func (export "qsort_bench") (param $n i32) (result i32)
        (local $i i32) (local $s i32)
        (local.set $s (i32.const 0x12345678))
        (local.set $i (i32.const 0))
        (block $fd (loop $fl
          (br_if $fd (i32.ge_u (local.get $i) (local.get $n)))
          (local.set $s (i32.add (i32.mul (local.get $s) (i32.const 1664525)) (i32.const 1013904223)))
          (i32.store (i32.shl (local.get $i) (i32.const 2)) (local.get $s))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $fl)))
        (call $qs (i32.const 0) (i32.sub (local.get $n) (i32.const 1)))
        (i32.xor (i32.load (i32.const 0)) (i32.load (i32.shl (i32.sub (local.get $n) (i32.const 1)) (i32.const 2)))))
    )"""),

    ("memscan", "memscan_bench", [32768], 25, """(module
      (memory 2)
      (func (export "memscan_bench") (param $n i32) (result i32)
        (local $i i32) (local $acc i32)
        (local.set $i (i32.const 0))
        (block $d0 (loop $l0
          (br_if $d0 (i32.ge_u (local.get $i) (local.get $n)))
          (i32.store (local.get $i) (i32.mul (local.get $i) (i32.const 2654435761)))
          (local.set $i (i32.add (local.get $i) (i32.const 4)))
          (br $l0)))
        ;; Copy 32 KiB word-by-word and compute rolling XOR/rotate checksum
        (local.set $i (i32.const 0))
        (block $d1 (loop $l1
          (br_if $d1 (i32.ge_u (local.get $i) (local.get $n)))
          (i32.store offset=32768 (local.get $i) (i32.load (local.get $i)))
          (local.set $acc (i32.xor (i32.rotl (local.get $acc) (i32.const 5)) (i32.load offset=32768 (local.get $i))))
          (local.set $i (i32.add (local.get $i) (i32.const 4)))
          (br $l1)))
        (local.get $acc))
    )"""),

    ("bsearch", "bsearch_bench", [16384], 25, """(module
      (memory 2)
      (func (export "bsearch_bench") (param $n i32) (result i32)
        (local $i i32) (local $q i32) (local $lo i32) (local $hi i32) (local $mid i32) (local $v i32) (local $key i32) (local $sum i32)
        (local.set $i (i32.const 0))
        (block $fd (loop $fl
          (br_if $fd (i32.ge_u (local.get $i) (local.get $n)))
          (i32.store (i32.shl (local.get $i) (i32.const 2)) (i32.mul (local.get $i) (i32.const 3)))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $fl)))
        (local.set $q (i32.const 0))
        (block $qd (loop $ql
          (br_if $qd (i32.ge_u (local.get $q) (i32.const 4000)))
          (local.set $key (i32.mul (i32.rem_u (i32.mul (local.get $q) (i32.const 997)) (local.get $n)) (i32.const 3)))
          (local.set $lo (i32.const 0))
          (local.set $hi (i32.sub (local.get $n) (i32.const 1)))
          (block $bd (loop $bl
            (br_if $bd (i32.gt_s (local.get $lo) (local.get $hi)))
            (local.set $mid (i32.shr_u (i32.add (local.get $lo) (local.get $hi)) (i32.const 1)))
            (local.set $v (i32.load (i32.shl (local.get $mid) (i32.const 2))))
            (if (i32.eq (local.get $v) (local.get $key))
              (then (local.set $sum (i32.add (local.get $sum) (local.get $mid))) (br $bd))
              (else
                (if (i32.lt_s (local.get $v) (local.get $key))
                  (then (local.set $lo (i32.add (local.get $mid) (i32.const 1))))
                  (else (local.set $hi (i32.sub (local.get $mid) (i32.const 1)))))))
            (br $bl)))
          (local.set $q (i32.add (local.get $q) (i32.const 1)))
          (br $ql)))
        (local.get $sum))
    )"""),
]


def bench_aot(wasm_path, name, export_name, call_args, iters, td):
    aot_c = os.path.join(td, f"aot_{name}.c")
    r_emit = subprocess.run([CW_CLI, "aot", wasm_path, aot_c], capture_output=True, text=True, check=True)
    if int(parse_kv(r_emit.stdout)["status"]) != 0:
        raise RuntimeError(f"AOT emit failed on {name}: {r_emit.stdout}")
    drv = os.path.join(td, f"aot_drv_{name}.c")
    exe = os.path.join(td, f"aot_exe_{name}")
    arg_str = ", ".join([f"{a}ULL" for a in call_args])
    call_expr = f"cw_exp_{export_name}(&ctx" + (f", {arg_str}" if arg_str else "") + ")"
    with open(drv, "w") as f:
        f.write(f"""#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "{aot_c}"
static uint64_t now_ns(void){{struct timespec ts;clock_gettime(CLOCK_MONOTONIC,&ts);return (uint64_t)ts.tv_sec*1000000000ULL+(uint64_t)ts.tv_nsec;}}
static int cmp_u64(const void*a,const void*b){{uint64_t x=*(const uint64_t*)a,y=*(const uint64_t*)b;return (x>y)-(x<y);}}
int main(void){{
  static uint8_t mem[4*1024*1024];
  cw_ctx_t ctx={{mem,sizeof(mem),2,65536,0,5000000000ULL,{{0}}}};
  cw_init(&ctx);
  uint64_t r={call_expr};
  if(ctx.trap){{fprintf(stderr,"aot trap=%u\\n",ctx.trap);return 1;}}
  uint64_t iters={iters}ULL;
  uint64_t *s=malloc(iters*sizeof(uint64_t));
  volatile uint64_t sink=0;
  for(uint64_t i=0;i<iters;i++){{
    uint64_t t0=now_ns();
    r={call_expr};
    uint64_t t1=now_ns();
    sink^=r;
    s[i]=t1-t0;
  }}
  qsort(s,iters,sizeof(uint64_t),cmp_u64);
  printf("aot_ns=%llu res=%llu\\n",(unsigned long long)s[iters/2],(unsigned long long)r);
  free(s);
  return 0;
}}
""")
    subprocess.run(["clang", "-std=c11", "-O3", "-march=native", "-Wno-unused-function", "-Wno-unused-label", "-Wno-unused-variable", drv, "-o", exe], check=True)
    r = subprocess.run([exe], capture_output=True, text=True, check=True)
    return parse_kv(r.stdout)


def main():
    os.makedirs(RESULTS_DIR, exist_ok=True)
    # Compile cw_bench with clang -O3 -march=native: against the generated C named by $CW_C (its header
    # next to it, e.g. out/jit/cw_interp.c for the current sources), by default the dist/ release.
    cw_c = os.path.abspath(os.environ.get("CW_C") or os.path.join(REPO, "dist/clever_wasm.c"))
    subprocess.run([
        "clang", "-std=c11", "-O3", "-march=native", f'-DCW_HEADER="{cw_c[:-2]}.h"',
        os.path.join(REPO, "bench/cw_bench.c"), cw_c,
        "-o", CW_BENCH,
    ], check=True)

    load1 = os.getloadavg()[0]
    meta = {
        "timestamp_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "machine": platform.machine(),
        "os": platform.platform(),
        "cpus": os.cpu_count(),
        "load1_start": round(load1, 2),
        "validation": [],
        "execution": [],
    }

    with tempfile.TemporaryDirectory(prefix="cw-bench-") as td:
        wasm_paths = {}
        for name, exp, args, iters, wat in WORKLOADS:
            p = os.path.join(td, f"{name}.wasm")
            wat2wasm(wat, p)
            wasm_paths[name] = p

        # 1. Validation benchmarks (small / medium / large)
        val_targets = [
            ("small_fib", wasm_paths["fib"], 2000),
            ("medium_sha256", wasm_paths["sha256"], 1000),
            ("large_clever_wasm", os.path.join(REPO, "dist/clever_wasm.wasm"), 100),
        ]
        print("=== 1. Module Parse + Full Validation Benchmarks (median ns) ===")
        for label, wp, iters in val_targets:
            sz = os.path.getsize(wp)
            cw_kv = parse_kv(subprocess.run([CW_BENCH, "val", wp, str(iters)], capture_output=True, text=True, check=True).stdout)
            rs_kv = parse_kv(subprocess.run([RUST_BIN, "bench-val", wp, str(iters)], capture_output=True, text=True, check=True).stdout)
            row = {
                "name": label,
                "bytes": sz,
                "iters": iters,
                "clever_wasm_ns": int(cw_kv["cw_val_ns"]),
                "wasmi_parse_ns": int(rs_kv["wasmi_parse_ns"]),
                "wasmtime_validate_ns": int(rs_kv["wasmtime_validate_ns"]),
            }
            meta["validation"].append(row)
            r_wi = row["clever_wasm_ns"] / max(1, row["wasmi_parse_ns"])
            r_wt = row["clever_wasm_ns"] / max(1, row["wasmtime_validate_ns"])
            print(f"  {label:18} ({sz:6d} B): clever={row['clever_wasm_ns']/1000:7.2f} us | wasmi={row['wasmi_parse_ns']/1000:7.2f} us ({r_wi:.2f}x) | wasmtime={row['wasmtime_validate_ns']/1000:7.2f} us ({r_wt:.2f}x)")

        # 2. Execution benchmarks (7 workloads across 4 engines!)
        print("\n=== 2. Execution Benchmarks: clever-wasm Interp & AOT-C vs wasmi & wasmtime JIT ===")
        for name, exp, cargs, iters, _ in WORKLOADS:
            wp = wasm_paths[name]
            cw_kv = parse_kv(subprocess.run([CW_BENCH, "exec", wp, exp, str(iters)] + [str(a) for a in cargs], capture_output=True, text=True, check=True).stdout)
            rs_kv = parse_kv(subprocess.run([RUST_BIN, "bench-exec", wp, exp, str(iters)] + [str(a) for a in cargs], capture_output=True, text=True, check=True).stdout)
            aot_kv = bench_aot(wp, name, exp, cargs, iters, td)

            cw_res = int(cw_kv["res"])
            rs_res = int(rs_kv["res"])
            aot_res = int(aot_kv["res"])
            assert cw_res == rs_res == aot_res, f"RESULT MISMATCH on {name}: cw={cw_res} rs={rs_res} aot={aot_res}"

            row = {
                "name": name,
                "export": exp,
                "args": cargs,
                "iters": iters,
                "result": cw_res,
                "fuel_used": int(cw_kv["fuel_used"]),
                "cw_interp_ns": int(cw_kv["cw_interp_ns"]),
                "cw_aot_ns": int(aot_kv["aot_ns"]),
                "wasmi_ns": int(rs_kv["wasmi_ns"]),
                "wasmtime_ns": int(rs_kv["wasmtime_ns"]),
            }
            meta["execution"].append(row)
            r_interp_wi = row["cw_interp_ns"] / max(1, row["wasmi_ns"])
            r_aot_wt = row["cw_aot_ns"] / max(1, row["wasmtime_ns"])
            print(f"  {name:10} res={cw_res:10d} | cw-interp={row['cw_interp_ns']/1000:8.1f} us vs wasmi={row['wasmi_ns']/1000:8.1f} us ({r_interp_wi:.2f}x) | cw-aot={row['cw_aot_ns']/1000:7.1f} us vs wasmtime={row['wasmtime_ns']/1000:7.1f} us ({r_aot_wt:.2f}x)")

    meta["load1_end"] = round(os.getloadavg()[0], 2)
    out_json = os.path.join(RESULTS_DIR, "latest.json")
    with open(out_json, "w") as f:
        json.dump(meta, f, indent=2)
    print(f"\nSaved raw results to bench/results/latest.json (load1: {meta['load1_start']} -> {meta['load1_end']})")


if __name__ == "__main__":
    main()
