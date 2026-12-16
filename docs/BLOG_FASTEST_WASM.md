# Proofs and Speed in the Same WebAssembly Runtime: Building cleverWASM

*How a zero-`unsafe`, zero-heap, zero-trap WebAssembly runtime written in CleverLang ends up level
with V8 TurboFan, ahead of Wasmtime, and able to boot real Linux 7.3.8, with every number tied to a
file in this repository.*

---

## TL;DR

- **cleverWASM** is a WebAssembly 2.0 runtime written in CleverLang. It has a strict validator, a
  fuel-metered interpreter, an AOT-to-C11 compiler, a native **ARM64** JIT (with a Tier-2 SSA
  compiler, `WasmIR`) and a native **x86_64** JIT (BMI2, AVX2, 512-bit AVX-512).
- Every exported compiler entry point is `@noabort(strict)` and is built with
  `--require-noabort`: **0 trap sites, 0 `unsafe` blocks, 0 heap allocations** in `src/*.clvr`.
  Floating point is strict IEEE-754 round-to-nearest-even with **no FMA contraction**.
- **478 machine-checked laws** in 5 law files: 470 `proof by bv` and 8 Lean. For each `bv` law,
  the SAT solver refutes the negation and the Clever kernel re-checks the LRAT certificate. This
  release adds 156 of them. One older law, `xjit_pow2_remu64_exact`, needs more than the
  solver's 60 s budget on our M-series dev machine, so 477 of 478 re-prove there from an empty
  cache (§7).
- On the **152-workload `wasm.fyi` suite**, steady-state geomean is `270.36 µs` on AMD EPYC Zen 5
  against V8 TurboFan's `270.69 µs`. That is a 0.1 % edge, with cleverWASM winning 67 of the 152
  workloads, so call it a tie. cleverWASM is **1.15× faster than Wasmtime** and **#1 on
  end-to-end time (`3.12 ms` vs `59.56 ms`) and peak RSS (`5.47 MiB` vs `65.03 MiB`)**.
- It boots **real Linux 7.3.8** (`unkernel.wasm`, 15,849 functions) to a shell prompt in
  **`29.27 ms`**, **4.90× faster than Node/V8**. It is faster on all four BusyBox workloads, and
  the combined run uses **2.08× less RSS**.
- On **`libsodium`** (Frank Denis's benchmark suite), 106/106 modules compile natively. The
  geomean is `1.790×` native, against Wasmtime 48.0.11's `1.943×`.

Every figure below is copied from [`BENCHMARKS.md`](../BENCHMARKS.md),
[`VERIFICATION.md`](../VERIFICATION.md), or a commit message, and is cited. Where a figure looks
weak, it appears anyway.

---

## 1. The Bet: Formal Verification and Hardware-Limit Performance Aren't Opposites

The usual assumption is that a verified compiler is slow and a fast compiler is unverified. The
assumption comes from cost. Proving a whole optimizing compiler correct, CompCert-style, takes
years. That leaves most people choosing between a slow verified engine and a fast unverified one.

We bet on a narrower target. **Prove the small pure functions that bugs actually live in, and keep
the large stateful emitter honest with differential testing against a verified interpreter.**
WebAssembly JIT bugs cluster in a few places:

| Bug class | Where it lives | What we prove |
|---|---|---|
| Sandbox escape via address arithmetic | effective address, bounds check, guard window | `base + off + width ≤ min(cur, len)` over exact U128; signed fast path == slow stub == validator |
| Encoder bit-twiddling | REX/ModRM/SIB/VEX/EVEX, AArch64 field packing | encode→decode roundtrips, injectivity, fixed-bit masks |
| Branch patching | displacement fields, `br_table` dispatch | no truncation per branch class; the clamp equals the interpreter's choice |
| Integer edge cases | `INT_MIN / -1`, shift masking, sign extension | trap codes, trap order, emitted words == interpreter result |
| Decoder canonicality | LEB128, UTF-8, section order | accept exactly the spec language; reject overlong forms |

All of these are pure functions over words. **`proof by bv` handles that fragment completely**:
it bit-blasts the law, gives the negation to CaDiCaL, and has the Clever kernel re-check the LRAT
refutation certificate. Most laws prove in about a second, which is fast enough for
`tools/build_jit.sh` to re-prove the JIT and VM laws from an empty cache on every build.

The rest of the JIT is a large stateful emitter with register caches, spill slots and fused
sequences, and it is tested instead of proven. Every build runs **59,181 differential calls per
architecture** against the interpreter: **118,362 / 118,362** bit-exact on status, results, memory
and globals ([`VERIFICATION.md`](../VERIFICATION.md)).

---

## 2. Zero-Trap, Zero-Heap Compilation in CleverLang

### `@noabort(strict)` and `--require-noabort`

CleverLang lets a function promise that it can never abort, and the compiler checks the promise.
Under `@noabort(strict)`, nothing reachable may panic on overflow, out-of-bounds indexing, or
division by zero:

```clever
@noabort(strict)
fun checkMemBounds(base: U32, offset: U32, width: U64, memBytes: U64): Bool {
  val ea = effectiveAddr(base, offset)          // U32 + U32 in U64: cannot wrap
  width <= memBytes && ea <= memBytes -% width  // explicit wrapping op, guarded
}
```

`clever c src/jit_api.clvr --require-noabort` fails the build if any reachable instruction can
trap. In practice, loops carry `decreases` measures, slice accesses sit behind explicit bounds
checks, and arithmetic that could overflow uses explicit wrapping operators (`+%`, `-%`, `*%`).
`VERIFICATION.md` records **0 trap sites** in both JITs.

`tools/jit_gate.py` also checks the generated C for `unsafe=0`, `heap=0`, and zero calls to
`__builtin_trap/abort/exit/malloc/calloc/realloc/free`. All memory, including the JIT's
compilation arenas, comes from flat, fixed-size buffers the host passes in. Peak RSS is a few
MiB as a result: `3.70 MiB` median across 152 workloads on M5 Max, against V8's `54.62 MiB`.

### Laws are ordinary code

A law is a Boolean expression over the shipped functions. This one, from
`src/jit_x86_64_laws.clvr`, runs the x86_64 `cmp ea, [r14 + MEMLIM]; jg slow` fast path through
an RFLAGS model (SDM Vol. 2 Appendix B) and shows that whenever the fast path lets an access
through, the access is in bounds:

```clever
law xjit_x86_bounds_fastpath_sound(base: U32, off: U32, width: U64, curBytes: U64):
  width == 0u64 || width > 8u64 || curBytes > 0x1_0000_0000u64 || {
    val ea = base.toU64() +% off.toU64()
    val memlim = curBytes -% 8u64
    val fastPasses = !xmCond(XC_G, xmCmp64(ea, memlim))
    !fastPasses || (ea.toU128() +% width.toU128() <= curBytes.toU128())
  }
  proof by bv
```

and here is one of the new laws in this release, `src/formal_fortress_laws.clvr`, which shows
that the Tier-2 register allocator's callee-saved masks are exactly the AAPCS64 sets:

```clever
law ff_ir_saved_masks_aapcs64(r: U64):
  r >= 32u64 || (
    (((IR_GSAVED >> r) & 1u64) == 1u64) == ((r >= 19u64 && r <= 26u64) || r == 29u64) &&
    ((((IR_GSAVED & 0xFBFF_FFFFu64) >> r) & 1u64) == 1u64) == ((r >= 19u64 && r <= 25u64) || r == 29u64) &&
    (((IR_FSAVED >> r) & 1u64) == 1u64) == (r >= 8u64 && r <= 15u64))
  proof by bv
```

The second conjunct covers the `global0 → x26` pinning from commit `d457a30`: once x26 is pinned,
the allocator's saved set has to shrink to x19–x25 and x29, and the proof checks that it does.

### Vacuity checking

A guarded law `!guard || claim` is worthless if the guard can never be false. `clever laws F
--vacuity` evaluates each guard on an edge grid and on random inputs, and asks the solver for an
input that falsifies the guard. **0 vacuous guards** is a release gate.

### What the laws catch, and what they don't

The law files are organized by the bug classes they rule out. `src/jit_laws.clvr` names its
laws after the CVE identifiers whose bug classes they defend against: `cve_34971_*` for widened effective
addresses and bounds checks, `cve_115889_*` for packed patch-record and arena field overflow,
`cve_115893_*` for `br_table` clamping and branch-displacement truncation. Some laws pin down
traps that are easy to miss in review. For example, `jit_not_trigger_exact` proves that the `xor
→ mvn/bic` fusion fires *only* for an all-ones constant at the operation's width, and never for
an i64 `xor` with `0xFFFF_FFFF` (commit message of the NOT-fusion change).

The laws do **not** cover stateful emitter bookkeeping. Commit `942e12f` fixed a real Tier-2 bug:
`irEmitArm64` did not reset `skipDepthUpdate`, `guardChildren`, `nanReady` and `immValid` between
functions, or sync `maxH`. The commit's headline result is "152/152 bit-exact". No law in the
repository covers that per-function state, and that kind of state is exactly what the bit-exact
differential gates are for. The split is deliberate: the laws cover the arithmetic, and the
differential suite covers the bookkeeping.

### This release: the Formal Verification Fortress

`src/formal_fortress_laws.clvr` adds **156 new `proof by bv` laws** (**478
total**: 128 VM/validator, 117 ARM64 JIT, 52 x86_64 JIT, 25 Tier-2 IR, 156 fortress). The
new laws cover gaps the earlier files left:

- **LEB128 decoder.** Inputs are rejected *iff* they are overlong. The consumed length is exactly
  the first terminator byte. A k-byte value fits in 7k bits (unsigned) or
  `[-2^(7k-1), 2^(7k-1))` (signed). Bytes after the terminator are never read. Canonical inputs
  are re-encoded byte-for-byte. Signed decoding equals `(raw << (32-7k)) >>s (32-7k)` computed
  with Wasm's own `i32.shr_s`.
- **UTF-8, proven in both directions.** The validator's 2-, 3- and 4-byte sequence predicates
  accept *exactly* RFC 3629. Each accepted sequence decodes to a scalar value in the right range
  with no surrogates, every scalar value's encoding is accepted, accepted sequences re-encode to
  themselves, and a lead byte fixes the sequence length. The surrounding slice loop is tested,
  not proven.
- **vmBuf layout.** All 9 regions (`OFF_GLOBALS … OFF_BRTAB`, then `OFF_CODE`) are contiguous. Each
  slot index below its capacity lands inside its region, and any two slots of different regions
  are distinct words (a single law over region pairs).
- **IEEE-754 bit laws.** For f32 and f64: `neg` is an involution that flips only bit 31/63, `abs`
  absorbs `neg`, `copysign` is last-writer-wins and keeps NaN payloads, canonical NaNs are
  positive and quiet with an empty payload, and every bit pattern is in exactly one of the 5 IEEE
  classes. Integers up to `2^24` (f32) and `2^53` (f64) convert exactly and truncate back. The
  `trunc`/`trunc_sat` overflow thresholds equal the exact bit patterns: `0x4F000000` for i32_s
  positive, `0x4F000001` for i32_s negative, `0x41E0000000200000` for f64 → i32_s negative.
- **Integer algebra.** Rotation composition, `ctz(x) == popcnt((x & -x) - 1)` including `x = 0`,
  the sign-extension tower, and `i32.wrap_i64` as a ring homomorphism for add/sub/mul/and/or/xor/
  shl. That last law is what licenses the JIT to narrow i64 arithmetic whose result is wrapped. A
  companion law records that narrowing `shr_u` is *not* sound unless the high half is zero.
  `popcnt` equals the sum of its per-byte popcounts, which is exactly the ARM64 lowering
  `cnt v.8b; addv`, and `rem_s` takes the sign of the dividend.
- **AArch64 alias decoding equals Wasm semantics.** `SXTB/SXTH/SXTW/UXTB/UXTH`, `LSL/LSR/ASR` (as
  `UBFM`/`SBFM`), and `ROR` (as `EXTR`) each compute the corresponding Wasm operation, through the
  same Arm ARM `DecodeBitMasks` model the JIT laws use. `SDIV` agrees with `i32.div_s` everywhere
  Wasm does not trap. At `INT_MIN / -1` and at `/ 0`, SDIV silently returns `INT_MIN` and `0`,
  which is why the ARM64 JIT emits explicit guards (`jit_divs32_guards_exact`). `SMULH(INT64_MIN, -1)` is `0`, so unlike `SDIV`
  it has no overflow edge. Also proven: the `UMULH` / `SMULH` identities for multipliers 0, 1, and
  powers of two.
- **Sandboxing.** The widened 32-bit effective address plus any ≤ 16-byte access stays inside the
  `8 GiB + 64 KiB` `PROT_NONE` reservation (`jit/jit_host.c:23`). The memory-limit check is sound
  for every access width. ARM64 frames are 16-byte aligned and keep `sp` aligned. The `br_table`
  clamp is monotone and idempotent. The interpreter's `call_indirect` sequence, which the JITs
  match bit-exactly, checks bounds (8), then null (9), then callee range (8), then signature
  (10, low 16 bits only). SysV and AAPCS64 callee-saved sets are respected. The vectorizers'
  runtime alias guards (ARM64 `subs; b.lo` on both wrapped differences, x86_64 with an in-place
  bypass) rule out overlap even when addresses wrap, and the ARM64 guard is tied to its emitted
  `SUBS`/`B.LO` through the NZCV model.
- **unkernel host.** kwemu's memory32 addressing (`add x16, x27, wA, uxtw`) splits each offset
  into an `add #hi, lsl #12` and a scaled `imm12` load offset; both immediates fit their 12-bit
  fields and reassemble exactly. The access stays inside the guard reservation, and kwemu's
  hard-coded vmBuf constants match `vm_layout.clvr`. The `(n + 15) & ~15u` arena rounding, the
  fiber frame (16-aligned, above the 16 KiB guard page), and linear probing in the fiber map
  (`(idx + step) & 1023` visits every slot exactly once) are proven too.

While we wrote these laws, the solver argued back. It refuted two of our own draft laws within
about a second each:
- A `br_table` address law whose overflow guard was too loose, so `base + 4n` could wrap.
- An int→float round-trip whose exponent guard admitted `2^24 < a < 2^25`. Those values need 25
  significant bits and are *not* exact in f32.

Both bugs were in the laws, not the JIT, and both were fixed before they could certify anything
false. Other laws stalled. Equivalences between two different 64-bit multipliers or dividers (full
`UMULH:MUL` = 128-bit product, i64 `div/rem` reconstruction) did not finish within the solver's 60 s
budget. We dropped those laws instead of shipping them unproven or quietly weakening them.

Some of this needed reference models. The `bv` kernel does not translate float primitives
(`f32.fromu32`), and it does not unfold bodies that use early `return` or return tuples, as
`f32TruncU64Mag` and `truncFloatToInt` do. For those, the law file contains an expression-form,
line-for-line copy of the shipped algorithm (`ffF32TruncMag`, `ffF64TruncMag`), and the law
proves the property of that algorithm. Each model is labelled in the file. Because a copy can
drift, we also ran `clever test`, which can execute float primitives, against the shipped
functions. On about 20,000 inputs each, the models equal `f32TruncU64Mag`, `f64TruncU64Mag`, the
saturating `truncFloatToInt` path, and the hardware conversions `f32.convert_i32_u` /
`f64.convert_i64_u` on the exact range. The C-host invariants
(`kwemu`, fibers) are restatements of the exact arithmetic in `jit/unkernel_host.c` and
`jit/unkernel_kwemu_jit.c`.

---

## 3. Anatomy of Both JITs

### Apple Silicon M5 Max: ARM64, NEON, and the Tier-2 `WasmIR`

**Tier-1** is a single-pass compiler over the interpreter's own flat bytecode.
`src/jit_cfg.clvr` runs a forward dataflow pass that **checks** every structural fact the emitter
relies on: branch-target heights, popped-value existence, index ranges, and call signatures. If
any check fails, that function runs in the verified interpreter, which is exact by construction.
From V8's ARM64 single-pass playbook (`5550a37`), the emitter takes:

- a separate 8-GP + 8-FP 16-register call ABI
- leaf fast entry with the depth check elided
- `tst`/`ccmp`/`cmp+b.cc` peepholes
- a 4-entry frame-slot cache

Later commits added if-conversion of pure arms into `csel` (`e9ca2ce`), NOT-fusion into
`bic`/`orn`, and NEON `ld2`/`st2` multi-stream loops (`c53cd5a`).

**Tier-2** (`src/ir_*.clvr`, commits `63bf1a6`, `75d9338`, `d457a30`) builds SSA `WasmIR`
inside a function-local, fixed-size arena. Integer constant folding delegates to the
interpreter's own primitives, and trapping operators and floating-point arithmetic never enter the
folder (`ir_opt.clvr`). On top of that it adds bank-split interprocedural register allocation,
pins `global0` to `x26`, and devirtualizes calls (`d457a30`). It merged at **57,790 / 57,790**
bit-exact differential calls with 0 trap sites.

Result on 152 workloads (M5 Max), as published in `BENCHMARKS.md` for the Tier-1 V8-playbook
build (`5550a37`). Tier-2's `wasm.fyi` numbers aren't in `BENCHMARKS.md` yet. Steady-state
geomean is `192.83–202.75 µs` against V8 TurboFan `203.23 µs`, JSC OMG `207.21 µs`, and Wago `268.74 µs`. All 30 PolyBench kernels run
`19.14 vs 20.19 µs` against V8, with 25/30 wins. **#1 end-to-end on 152/152** (`3.58 ms` vs V8's
`51.95 ms`), because compiling takes `0.99 ms` against V8's `10.27 ms`.

### AMD EPYC 9B45 / Zen 5: x86_64, BMI2, and 512-bit AVX-512

The x86_64 JIT (`src/x86_64_*.clvr`, `src/jit_x86_64_opt.clvr`) uses BMI2 (`shlx`/`sarx`/
`rorx`), BMI1 `andn`, VEX 3-operand scalar FP, and a dynamic XMM pool. Every f32 kept in an XMM
register has bits 32–63 zero, so 8-byte spills are canonical without round-trips through a GPR.
Further features:

- range-guard CSE
- a 6-entry rotating spill cache
- `add/adc/setc` carry chains
- EVEX vector rotates for ARX crypto (`xjit_evex_vrot512_fields`)

The loop vectorizer emits **native 512-bit AVX-512** and is strict IEEE-754:

> "Scalar additions preserve Wasm reduction order, and each arithmetic instruction is emitted
> separately (no contraction)." (`src/x86_64_avx2.clvr`)

There is **no FMA** anywhere. A fused multiply-add rounds once instead of twice, so it changes
results, and Wasm forbids it. PolyBench still wins **23/30 against V8** (`0.850×`), for example
`floyd-warshall` at `0.39×`, `jacobi-1d` at `0.42×`, and `bicg` at `0.44×`, while staying
bit-exact.

Result on 152 workloads (Zen 5):

| Engine | Steady GM | Compile | First call | End-to-end | Peak RSS |
|---|---:|---:|---:|---:|---:|
| **cleverWASM** | **270.36 µs** | 1.37 ms | **325.15 µs** | **3.12 ms** | **5.47 MiB** |
| V8 TurboFan 14.6 | 270.69 µs | 16.25 ms | 387.44 µs | 59.56 ms | 65.03 MiB |
| Wasmtime Cranelift 51.0.1 | 312.20 µs | 11.94 ms | 375.36 µs | 14.66 ms | 13.62 MiB |
| Wago Railshot (148/152 pass) | 346.78 µs | 1.15 ms | 412.89 µs | 5.28 ms | 13.87 MiB |
| wazero 1.12.0 | 577.87 µs | 6.00 ms | 1,259.69 µs | 12.36 ms | 27.43 MiB |

The steady-state result against V8 TurboFan is a **tie**: 0.1 % on the geomean, with cleverWASM
winning 67 of the 152 workloads. The clear wins are compile time (11.8× faster), first call,
end-to-end time (19.1× faster), and memory (11.9× lower). By category, cleverWASM leads V8 on
`calls` (`0.561×`), `polybench` (`0.850×`), `engines` (`0.942×`) and `edge` (`0.974×`), and is
level on `dsp` (`1.003×`) and `serialization` (`1.008×`). The Wave-3 merge commit (`ea71cb2`)
reports a newer `262.13 µs` (`0.968×` V8). That number is not in `BENCHMARKS.md` yet, so treat it
as provisional.

---

## 4. Anti-Benchmaxxing Discipline

Benchmark-specific pattern matchers are the oldest trick in the JIT business. Our rules:

1. **Zero benchmark-specific matchers.** Every optimization is a general rewrite over Wasm
   semantics and is backed by a law or the differential suite.
2. **Strict IEEE-754, no FMA, no fast-math.** We give up the vectorization shortcuts that change
   bits.
3. **`ocorp` bytecode diversification.** The same 152 programs are re-emitted with semantically
   equivalent but structurally different bytecode, so a compiler that recognizes byte sequences
   gets no advantage. On Zen 5, cleverWASM passes **152/152 public + 152/152 `ocorp` balanced =
   304/304 bit-exact**. Diversified geomean is `304.73 µs` against `270.36 µs` public, so
   diversified code costs us about 13 %. That cost is the honest result of compiling generic
   bytecode, and we publish it. Getting there required one real fix: `ocorp`'s
   `brotli-web-roundtrip` start function overran a 10 M fuel budget, which was raised to 1 B while
   keeping explicit metering.
4. **Losses stay in the tables.** On the 10-workload core suite on M5 Max, JSC beats us on `fib`
   (`394.04` vs `524.00 µs`) and V8 (Node) wins `quicksort` (`36.38` vs `48.71 µs`). On Zen 5, our own AOT-to-C path
   (`clever-aot`, `0.46×` Wasmtime) is faster than the JIT (`0.79×`).

---

## 5. Booting Real Linux 7.3.8 (`unkernel.wasm`)

[`unkernel`](https://unkernel.dev) is a 12.73 MiB Wasm module: a real Linux 7.3.8 kernel, a Zig
AArch64 emulator (`kwemu`), and a BusyBox v1.37.0 initramfs with 256 MiB of guest RAM. It has
**15,849 defined functions** and **3,584,002 Wasm instructions**.

- All 15,849 functions compile natively to `12.58 MiB` of ARM64, with **0 traps and 0 kernel
  panics**.
- A native ARM64 **`kwemu` host-JIT bridge** (`jit/unkernel_kwemu_jit.c`) compiles hot guest
  AArch64 blocks directly: `112–117` blocks in `6.00 ms`, about 5× faster than V8's `30 ms`. It
  uses guard-backed memory, tail-call chaining, native `SMULH`/`UMULH`, and NEON. It was
  stress-tested with 17,704 compiled modules and 0 failures.
- Guest tasks run on a **25-instruction ARM64 fiber switcher** (`jit/fiber_arm64.S`) with
  256 KiB stacks behind a 16 KiB `PROT_NONE` guard. Frame alignment and fiber-map probe coverage
  are among this release's proofs.

| 3-run median, 256 MiB guest | cleverWASM + kwemu JIT | Node/V8 + JSPI | Speedup | Peak RSS (CW vs V8) |
|---|---:|---:|---:|---:|
| Boot to `# ` prompt | **29.27 ms** | 143.31 ms | **4.90×** | 119.7 vs 215.4 MiB |
| `ash` 5,000-iteration loop | **193.06 ms** | 245.56 ms | 1.27× | 120.4 vs 231.6 MiB |
| `seq 1 5000 \| sort -nr \| head -n 1` | **131.80 ms** | 189.25 ms | 1.44× | 120.5 vs 244.4 MiB |
| `dd` 4 MiB \| `gzip -c \| wc -c` | **112.27 ms** | 154.94 ms | 1.38× | 120.1 vs 237.2 MiB |
| `dd` 4 MiB \| `sha256sum` | **53.77 ms** | 85.50 ms | 1.59× | 119.9 vs 219.0 MiB |
| **All 4 combined** | **397.48 ms** | 493.52 ms | **1.24×** | **121.1 vs 251.4 MiB (2.08×)** |

The boot time is the headline number, and the combined `1.24×` is the more representative one.

---

## 6. The `libsodium` Reality Check

Microbenchmarks flatter whoever tuned for them, and cryptography does not. We ran Frank Denis's
(**[@jedisct1](https://github.com/jedisct1)**) `libsodium` benchmark suite: libsodium commit
`2a15872a`, Zig `0.17.1`, `wasm32-wasi --release=fast -Dcpu=lime1`, pinned to one Zen 5 core,
compared against Wasmtime 48.0.11 and native x86_64.

The first milestone was **coverage**: **106 / 106 modules and 12,607 / 12,607 functions compile
natively** with 0 interpreter fallbacks, at a median JIT compile time of `2.21 ms`. Only then do
the timings mean anything:

| Subset | N | cleverWASM | Wasmtime 48.0.11 | Ratio |
|---|---:|---:|---:|---:|
| All valid non-zero tests | 95 | **1.790× native** | 1.943× native | **0.921×** |
| 85-test subset | 84 | **1.685×** | 1.858× | 0.907× |
| Non-quantized (`native ≥ 5 µs`) | 77 | **2.020×** | 2.033× | 0.994× |
| Heavy (`native ≥ 1 ms`) | 29 | 2.327× | **2.325×** | 1.001× |

Read the last two rows carefully. The advantage is concentrated in the short tests. On the 77
non-quantized tests it narrows to `0.994×`, and on the 29 heavy tests (`native ≥ 1 ms`) cleverWASM
and Cranelift are **dead even**. We have not yet isolated where the short-test advantage comes
from. Wins like `secretbox_easy2` (1.68× faster) and `box_easy2` (1.56×)
are real, and so is the tie.

---

## 7. Exact, Reproducible Commands

```sh
# Formal laws: prove, test, vacuity (CleverLang 0.3.x)
export CLEVER_BIN=/path/to/clever
$CLEVER_BIN prove src/formal_fortress_laws.clvr -o src/formal_fortress_laws.proofs.json
$CLEVER_BIN test  src/formal_fortress_laws.clvr --all   # --all: also run the proven laws
$CLEVER_BIN laws  src/formal_fortress_laws.clvr --vacuity
tools/verify_all_proofs.sh          # every src/*laws.clvr, one summary line each
tools/prove_jit_laws.sh             # ARM64 JIT + VM laws (empty-cache release gate)

# ARM64 build, differential conformance, benchmarks
tools/build_jit.sh --no-bench --fuzz 1000
python3 bench_latest/run.py --rounds 5 --iters 41 --warmup-ms 100 \
  --engines clever-jit,clever-aot,v8-node,v8-deno,jsc-bun,wasmtime-speed,wasmi,clever-interp

# x86_64 (Zen 5)
tools/build_jit_x86_64.sh

# Linux 7.3.8
tools/build_unkernel.sh
```

| Gate | Result | Source |
|---|---|---|
| Trap sites (`--require-noabort`) | 0 (ARM64 + x86_64)\* | `VERIFICATION.md` |
| `unsafe` / heap / `abort` / `malloc` in generated C | 0 / 0 / 0 / 0 | `tools/jit_gate.py` |
| Machine-checked laws | **478** declared; 477 re-proven from an empty cache on the dev machine (one pre-existing x86_64 law times out at 60 s), 0 vacuous | `tools/verify_all_proofs.sh` |
| Differential conformance | 118,362 / 118,362 (ARM64 + x86_64) | `VERIFICATION.md` |
| Tier-2 differential at merge | 57,790 / 57,790 | `d457a30` |
| Official spec tests | 17,929 / 18,218 (2,184 / 2,184 invalid/malformed) | `README.md` |
| ASan+UBSan fuzzing | 300,000 inputs, 0 findings | `VERIFICATION.md` |
| Mutation testing | 30 / 30 planted bypasses killed | `VERIFICATION.md` |
| `wasm.fyi` + `ocorp` | 152/152 + 152/152 bit-exact | `BENCHMARKS.md` |

\*For this post we re-ran `--require-noabort` on the ARM64 entry point only (passes). At
`ea71cb2`, `src/jit_x86_64_api.clvr` does not compile: `JitState` has no field `fpCallerEnd`.

---

## What We Learned

1. **Prove the arithmetic, differentially test the bookkeeping.** Laws over pure helpers are fast
   enough to re-prove on every build. The stateful emitter needs a bit-exact oracle, and the
   verified interpreter is one.
2. **Fixed buffers are a performance feature.** With no allocator and no GC, the JIT runs in a
   `3.70 MiB` (M5 Max) and `5.47 MiB` (Zen 5) median peak RSS, and it compiles 10–12× faster
   than V8 (`0.99` vs `10.27 ms`, `1.37` vs `16.25 ms`).
3. **Strict IEEE-754 costs less than people assume.** We have no FMA and still win 23 of 30
   PolyBench kernels against V8 on Zen 5.
4. **Publish the ties.** A 0.1 % geomean lead with 67/152 per-workload wins is a tie, and saying
   so is what makes the 19.1× end-to-end and 11.9× RSS numbers credible.

*cleverWASM is Apache-2.0 with the LLVM exception. Benchmarks credit: `wasm.fyi` corpus, Frank
Denis's libsodium suite, and the `unkernel` project.*
