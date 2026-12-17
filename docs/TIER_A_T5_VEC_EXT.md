# Tier A Track T5: SLP, crypto and byte-loop vectorization extensions

Branch `wt-t5-slp-crypto-vec`, on `70537e6`. Measured 2026-12-17 on M5 Max and Zen 5 (`AMD EPYC 9B45`, `clevergcp`).
All new logic is in `src/ir_vec_ext.clvr` and all new proofs in `src/ir_vec_ext_laws.clvr`. The hooks in existing files are a few lines each.

## Summary

| | Result |
|---|---|
| bench_latest `chacha20` (32 blocks), M5 Max | 3.83 → **2.17 µs** (target < 2.2 µs), checksum unchanged |
| bench_latest `chacha20`, Zen 5 | 3.81 → **2.74 µs** (−28%), checksum unchanged |
| Public, Zen 5 (12 rounds, 11 changed workloads) | changed −3.3% (geomean 0.9669); all 152 ≈ −0.24% |
| Balanced `ocorp`, Zen 5 (12 rounds, 5 changed workloads) | changed −1.6% (geomean 0.9844); all 152 ≈ −0.05% |
| Public / Balanced, M5 Max (ABBA, 10 rounds) | neutral: 151 of 152 images byte-identical per corpus; the one changed workload moved within ±1.2% (see below) |
| Laws | 41 new bv laws, 41/41 proven, 0 failed, 0 vacuous, 0 guard-never-true (1,458 → 1,499) |
| `run_jit_diff.py --fuzz 2000 --seed 21` | ARM64 110,060 calls, Zen 5 110,060 calls, **0 disagreements** on both |
| `test_unkernel.py --require` (M5) | 19/19 |
| Safety (`tools/jit_gate.py safety`) | `jit_api`, `jit_x86_64_api` and `api` each 0 trap sites (`--require-noabort`); 91 sources 0 unsafe, 0 heap; generated C fma=0 with `FP_CONTRACT OFF`. The gate's overall line still reads FAILED because of seven "attribution failed" entries (ir_avx, ir_neon, jit_simd128_*, jit_stack, jit_wide_arith); the unmodified base `70537e6` gives the same entries. |

On M5 the corpora barely move: the ARM64 code changes in one Public workload (`brotli-web-roundtrip`) and one Balanced workload (`lyon-path-tessellate`). The other 151 images are byte-identical to the base on each corpus. On Zen 5 the gains come from the x86_64 two-stream byte-compare prefix.

## Diagnostics

**ChaCha20 is a scalar problem.** Clang `-O3` builds the bench_latest kernel with **zero** `.4s` NEON instructions. Its speed comes from keeping the 16 state words, which the wasm addresses at constant offsets 64–124, in registers across the double-round loop. Before T5, Clever reloaded and re-stored every word in each quarter round: 3.46 µs. A four-wide vector ChaCha would be latency-bound on M5, because its column/diagonal shuffles sit on the critical path. Section 1 below promotes those cells: 2.29 µs. The rest of the gap was the per-block 64-byte copy loop. Its vector copy computed (64 − 1) >> 6 = 0 chunks, so all 16 iterations ran through about 20 instructions of runtime checks and then a scalar loop. Section 4 below removes that cost: **2.0–2.17 µs**.

**The corpora contain no explicit SIMD128.** A `wasm-objdump` scan finds no `v128`/`i32x4`/`i64x2`/`f64x2` instruction in any of the 152 Public or 152 Balanced modules. The XAR / VPTERNLOGD / REV fusions (section 3) therefore affect hand-written or SIMD-enabled wasm (the tests, Keccak/BLAKE-style kernels), not these corpora.

**2-lane f64 stencil SLP does not pay on M5.** `polybench/heat-3d` has nine adjacent `f64.store`s per inner iteration. `ivTryGroup` rejects them, because guarded groups inside loops are disabled. Two throw-away experiments in a scratch tree tested this:

| Change | heat-3d before | heat-3d after |
|---|---:|---:|
| Allow per-group guards inside loops | 26.6 µs | 38.7 µs (+45%) |
| Drop all guards (unsafe, measurement only) | 23.7 µs | 27.2 µs (+15%) |

The scalar code reuses loads across neighbouring stores; the vector groups reload them. The unsafe variant changed syrk, trmm, gemm, 2mm, jacobi-2d, fdtd-2d, seidel-2d and adi by at most ±1.6%. So outer-loop or strided 2-lane vectorization of these kernels has no measurable headroom on this core. It was not built.

**LLVM already unrolls tiny constant loops.** The corpora are LLVM output, so loops with a constant trip count of 16 or fewer are already straight-line code there. Section 4 changes one workload per corpus on ARM64, and it is aimed at hand-written and naively compiled wasm (bench_latest).

**Scalar SHA-2 is already fused.** On x86_64 the scalar backend already emits RORX and ANDN (`src/ir_x86_64.clvr`). On ARM64 it folds shifts into operands. SHA-256 rounds are a serial dependency chain, so 4-wide lanes do not apply to them; the message schedule could use them but was not attempted.

## Design (`src/ir_vec_ext.clvr`)

### 1. Constant-address cell promotion (`irPromoteCells`, before SSA)

A loop qualifies when it has 64 or fewer blocks and 8 or fewer entry edges, and every one of its blocks contains only whitelisted operations. Its only memory accesses must be full-width `i32`/`i64`/`f32`/`f64` loads and stores at constant addresses inside the module's minimum memory. It must have no call and no trapping instruction, and its cells must be disjoint, with one type per cell. Each such cell ("cell" = word) becomes a fresh slot:

- a new preheader loads every cell;
- loads become `VGET` and stores become `VSET`;
- every exit edge gets its own write-back block, which stores each cell the loop wrote.

`IrState.cellRange` admits the new slots to SSA phi placement (`src/ir_build.clvr`). `pcShape` rejects most loops before any address is resolved. Shared memory, regions and modules with zero minimum memory are skipped.

### 2. x86_64 byte-loop prefix (`ibAvx`)

`irByteLoops` now also runs for x86_64. `ibAvx` lowers the same `IB_FMT` plans as the NEON prefix:

- the same block count, three-tier scalar peel and memory clamp;
- 32-byte `VMOVDQU` steps while two or more blocks remain, then one 16-byte step for an odd last block;
- `VPCMPEQB`, `VPMINUB`/`VPMAXUB`/`VPSUBB` ranges, and a `VPSHUFB` nibble table with `VPBLENDVB` on the sign bit;
- `VPMOVMSKB` into r11, then `NOT` or `XOR 0xFFFF` for match loops, `TEST`/`JNZ`, and `TZCNT` for the lane;
- constants from a literal pool after a jump (`VPBROADCASTB` / `VBROADCASTI128` RIP-relative).

The block count is computed in r10/r11 before any register is saved, so loops of 16 or fewer iterations leave after about ten instructions.

**Policy.** x86_64 commits only two-stream compare plans (`veX86Plan`; `VE_X86_SCANS = false`). Each row below disables one plan kind on Zen 5 (paired, 5 rounds, 14 Balanced workloads). The geomean with all kinds enabled was 0.9891.

| Plan kinds disabled | Geomean | Notes |
|---|---:|---|
| match | 1.0071 | zig-lzss-codec 0.863 → 1.001: match plans carry the wins |
| scan | **0.9856** | quick-xml 1.025 → 0.998, minijinja 1.036 → 0.994, md4c-markdown 1.020 → 1.005 |
| nibble table | 0.9890 | |
| atom | 0.9843 | |

Scans on those parsers are short, and Zen 5's scalar loop is already fast. The scan lowering stays in the code, still covered by the laws and the `vec_ext` tests, for a future cost model.

### 3. SIMD128 ternary and rotate fusion (`veQCrypto`, `veArmQ`, `veX86Tern`)

These run after `irQCrypto` (`src/ir_simd.clvr`), which already forms EOR3/BCAX/RAX1 on ARM64 with FEAT_SHA3. Each fusion consumes only a single-use producer in the same block.

- **ARM64 (FEAT_SHA3).** `rotl64(a ^ b, n)` becomes `XAR Vd.2D, Vn.2D, Vm.2D, #(64 − n)`. Rotation by half the lane uses `REV32 .8H` (rotl32 by 16) or `REV64 .4S` (rotl64 by 32), one instruction instead of SHL + SRI.
- **x86_64 (AVX-512 VL).** `a ^ (b ^ c)` and `a ^ (b & ~c)` become one `VPTERNLOGD`. The destination is also the first source, so `veTernImm` derives the truth table from whichever operand is already in the destination, or copies `a` there. These are new sub-opcodes 0x210/0x211 (0x204/0x205 are taken by the x86 canonicalization subs). Without AVX-512 VL, or with `CW_JIT_NO_AVX512VL`, the existing three-instruction sequences remain.

In the `vec_ext` module, ARM64 emits 63 XAR, 35 EOR3, 19 BCAX and one each of REV32/REV64. Zen 5 emits 54 VPTERNLOGD.

### 4. Tiny counted loops (`irFlattenLoops`, before SSA, ahead of section 1)

A loop qualifies when:

- it is a single block with one entry edge;
- its `i32` counter is set to a constant in the entry block, stepped by a constant exactly once, and compared with a constant;
- `flTrips` finds that it runs 2–16 times;
- the body has no call or other argument-list operation;
- trips × body ≤ 160 instructions.

Such a loop becomes a chain of copies of its block. Before SSA every value that crosses the block boundary is a slot, so the copies run the original instructions in their original order, traps included. The final latch becomes a jump to the exit. The counters, addresses and tests become constants for promotion, forwarding and packing.

A first version allowed calls. `irCloneTestedBlock` does not remap argument lists, so every copy called with the first iteration's arguments. `test_unkernel.py` caught it (18/19 failed); the adversarial group now covers it with `flat_calls_ind`.

## Proofs (`src/ir_vec_ext_laws.clvr`)

There are 41 bv laws, proven by `tools/verify_all_proofs.sh src/ir_vec_ext_laws.clvr` (CaDiCaL plus LRAT checked by the Clever kernel). The result is 41/41, 0 failed, 0 vacuous and 0 guard-never-true; the receipt is in `src/ir_vec_ext_laws.proofs.json`. Where a law names the compiler's own functions, they are used directly: `veTernImm`, `veXar`, `veRev32H`, `veRev64S`, `ibRow`, `ibSetHas`, `ibRunMid`, `pcWidth`/`pcType`/`pcLoadOp`/`pcStoreOp`, `pcOverlap`, `flTrips`, `i32Rotl`, `i64Rotl`, `i64Rotr` and `i64Ctz`.

- **VPMOVMSKB + TZCNT**:
  - `ve_movmsk_lanes16`, `ve_movmsk_lanes32`: a lane mask produces exactly its bit pattern;
  - `ve_cmpeq_movmsk`;
  - `ve_tzcnt_first`: the lowest set lane, below 32;
  - `ve_pair_first`: a 32-byte step finds the lane two 16-byte steps would find;
  - `ve_match_not32`, `ve_match_xor16`: the complemented equal mask; lanes ≥ 16 stay clear;
  - `ve_found_pair`, `ve_found_single`, `ve_all_clear`: returned distance = 16·block + lane < 16n, and exactly 16n when every block is clear.
- **Block count and clamp**:
  - `ve_blocks_x86`: the x86 compare/subtract/shift sequence and its early exits equal the NEON reference count for all five bound forms;
  - `ve_clamp_reads`: SUB/JBE/SHR/CMOVA keep every read in bounds, and each read is the byte the wrapping i32 scalar address would read.
- **Predicates**:
  - `ve_range_from0`, `ve_range_to255`, `ve_range_mid`;
  - `ve_range_plan`: the literal chosen per case and `veRange`'s case order give exactly `lo ≤ v ≤ hi`, and the second literal is loaded exactly when `ibRunMid` counts it;
  - `ve_srlw_nibble`;
  - `ve_pool_rows`: the emitted literal pool holds the table rows;
  - `ve_table_lane`: the full PAND/PSHUFB/BLENDV/PSHUFB/PAND lane is set membership.
- **Ternary**:
  - `ve_tern_columns`;
  - `ve_tern_xor3_{a,b,c}`, `ve_tern_bcax_{a,b,c}`: each destructive operand order;
  - `ve_tern_tables`: 0x96, 0xB4, and the SHA-256 Ch 0xCA / Maj 0xE8 tables;
  - `ve_crypto_rewrites`: EOR3/BCAX/RAX1/XAR semantics against the matched wasm patterns.
- **Rotates and lanes**:
  - `ve_xar_lowering`: the immediate field `64 − n` and the register fields;
  - `ve_rev32_rotl16`, `ve_rev64_rotl32`;
  - `ve_arm_encodings`, checked against `llvm-mc`;
  - `ve_rotl32_lanes`: SHL + SRI on 32-bit lanes;
  - `ve_add32_lanes`: packed add has no carry across lanes;
  - `ve_xor_rotl_lanes`.
- **Cells**:
  - `ve_cell_ops`: load/store opcode pairs, widths and types;
  - `ve_cells_disjoint`: `pcOverlap` is exactly "a byte lies in both";
  - `ve_cell_inbounds`.
- **Flattened loops**: `ve_flat_trips_up`, `ve_flat_trips_down`, `ve_flat_trips_wrap`, which cover closed forms, a wrapping counter, a non-terminating NE test, and 17+ trips rejected.

## Correctness

| Check | ARM64 (M5 Max) | x86_64 (Zen 5) |
|---|---|---|
| `run_jit_diff.py --fuzz 2000 --seed 21` | 110,060 calls, 0 disagreements | 110,060 calls, 0 disagreements |
| `vec_ext` group | 3,367 calls, 0 disagreements | 0 disagreements; also with `CW_JIT_NO_AVX512VL=1` (before the last tests were added: 3,231 calls) |
| `bytevec`, `prefixes`, `short_prefix`, `simd_crypto` | 0 disagreements | 18,223 calls, 0 disagreements |
| `test_unkernel.py --require` | 19/19 | — |

The new `vec_ext` adversarial group (`tests/conformance/run_jit_diff.py`, also selectable with the new `--groups` option) covers:

- XAR for every n in 1..63, REV32/REV64, and a shared xor (no fusion);
- xor3/bcax in every operand order and with three live vectors (destination = any operand or none);
- a Keccak chi/theta/rho row;
- promoted cells: a ChaCha round loop, exits through `br_table` and to `unreachable`, NaN-payload f32/f64 cells, nested loops, a dynamic store that may hit a cell, and cells at and past the minimum memory with and without `memory.grow`;
- byte scans and ranges that start at every offset 0..66, leave at lanes 0..66, or run into the end of the 64 KiB page;
- strict IEEE f64×2 and f32×4 lanes on NaN payloads, ±0, ±inf and subnormals (`a·b + a` must not fuse);
- 18 flattened-loop shapes over every compare form, including wrapping and non-terminating counters, a trap in a chosen iteration, and direct and indirect calls.

## Measurements

### Zen 5 (paired `zpair.py`, adapter protocol, pinned to CPU 3, 11 samples per launch)

Only workloads whose native image differs from the base can move; the others are byte-identical. The final build changes 11 Public and 5 Balanced images.

| Suite | Rounds | Changed workloads | Geomean (changed) | W/L | All 152 (implied) | Compile (changed) |
|---|---:|---:|---:|---:|---:|---|
| Public | 12 | 11 | **0.9669** | 5/6 | ≈ 0.9976 | 20.76 → 20.02 ms |
| Balanced | 12 | 5 | **0.9844** | 3/2 | ≈ 0.9995 | 10.73 → 11.69 ms |

Public, per workload (new / base, steady):

| Workload | Ratio |
|---|---:|
| graphics/lodepng-encode | 0.837 |
| compression/zig-lzss-codec | 0.864 |
| graphics/stb-image-decode-png | 0.921 |
| compression/miniz-deflate | 0.981 |
| compression/brotli-web-roundtrip | 0.999 |
| compression/lz4-flex-block-codec | 1.001 |
| compression/miniz-inflate | 1.004 |
| crypto/tinygo-sha256-hmac | 1.006 |
| graphics/lodepng-decode | 1.008 |
| edge/tinygo-url-parse | 1.009 |
| compression/heatshrink-stream | 1.029 |

`heatshrink-stream` loses consistently (+2.9–3.4% in every run). Its candidate matches are short, so it pays the prefix's entry test on almost every call.

Balanced, per workload:

| Workload | Ratio |
|---|---:|
| compression/zig-lzss-codec | 0.862 |
| graphics/stb-image-decode-png | 0.927 |
| compression/miniz-inflate | 0.996 |
| compression/heatshrink-stream | 1.025 |
| edge/tinygo-url-parse | 1.133 |

`tinygo-url-parse` on the Balanced input is a real loss: a separate 9-round run gave 1.112, against 1.021 for the Public input. Its two-stream compares are short, so the prefix's entry test runs on nearly every call without paying off. A cost model for match length is the obvious next step.

### M5 Max (paired ABBA, adapter protocol)

`abba.py` (A, B, B, A; one adapter process per letter over the whole corpus; median of per-process medians). Load average 9–17 from other sessions throughout.

ARM64 images differ from the base in one workload per corpus (SHA-256 of the dumped image): Public `brotli-web-roundtrip` (122 words in one function) and Balanced `lyon-path-tessellate`. Every other image is byte-identical, so its true change is zero, and the measured change on those images shows how large the noise is:

| Run | Geomean change | W/L | Byte-identical workloads |
|---|---:|---:|---:|
| Public, all 152, 10 rounds | −0.46% | 85/67 | −0.48% (151) |
| Balanced, all 152, 10 rounds | +3.87% | 14/138 | ≈ +3.9% (151) |

In the Balanced run, per-process B/A ratios ranged from 0.966 to 1.220. Whole processes slowed down while other sessions burst, so these full-suite numbers are noise around zero, not a T5 effect.

Dedicated runs of the two changed workloads:

| Workload | 12 rounds (load ≈ 9) | 16 rounds (load 11–13) |
|---|---:|---:|
| Public brotli-web-roundtrip | −0.27% | −1.20% |
| Balanced lyon-path-tessellate | −0.19% | +0.49% |

T5 therefore does not move the M5 corpora measurably. Its M5 effects are bench_latest (chacha20 −43%) and explicit-SIMD crypto code.

### bench_latest

M5: `python3 bench_latest/run.py --engines clever-jit --clever-jit-bin <jit_bench> --rounds 8 --no-write`, base and T5 back to back, load average 12–15 from other sessions. Zen 5: `jit_bench_x86_64 --warmup-ms 100 <module> <export> 41 <arg>`, pinned to CPU 3; the table gives the median of 5 alternating runs. Checksums are identical in every run.

| Workload | M5 base | M5 T5 | Zen 5 base | Zen 5 T5 |
|---|---:|---:|---:|---:|
| chacha20 (32) | 3.83 µs | **2.17 µs** | 3.81 µs | **2.74 µs** |
| matmul_i32 (24) | 6.46 µs | 6.21 µs | 8.97 µs | 8.98 µs |
| json_scan (4897) | 3.67 µs | 3.62 µs | 6.13 µs | 6.13 µs |

## Not done

- No 4-wide i32 or 2-wide i64 SLP lanes for rotate/shift trees, and no f64×2/f32×4 broadening in `ivLaneMath`. The heat-3d experiment above showed 2-lane f64 stencil groups lose on M5. The corpora's SHA-2/ChaCha code is scalar and LLVM-optimized.
- No outer-loop or strided vectorization for syrk/heat-3d/trmm. The guard-free upper bound changed these by ±1.6% at most. stb-dxt-compress was not analysed.
- No VPTERNLOGD Maj/Ch fusion. Their truth tables are proven, and `v128.bitselect` already lowers to VPTERNLOGD.
- x86_64 scan prefixes are implemented but switched off (see the policy above).
