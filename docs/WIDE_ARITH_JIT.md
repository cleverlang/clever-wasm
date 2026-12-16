# Native wide-arithmetic JIT

The four Wasm 3.0 wide-arithmetic instructions (`0xFC 19..22`, VM ops `0xE3..0xE6`) compile to short
native sequences in the Tier-1 compilers of both targets. No wide instruction sends a function to the
interpreter.

| File | Contents |
|---|---|
| `src/jit_wide_arith.clvr` | both lowerings (`jEmitWide` for ARM64, `xEmitWide` for x86_64) and the pure register schedules they use |
| `src/jit_wide_laws.clvr` | 16 `proof by bv` laws about the schedules, the new x86 encodings and immediate forms |
| `src/jit_wide_laws.proofs.json` | the certificate: 16 proven, 0 failed, 0 vacuous |
| `tests/conformance/test_jit_wide_arith.py` | differential tests (interpreter, Python oracle, Wasmtime, V8) and kernel benchmarks |

The compilers that already handled these instructions are unchanged: the SIMD compilers (`vaWide` in
`src/jit_simd128_arm64.clvr`, `vxWide` in `src/jit_simd128_x86_64.clvr`), used when a function also
contains `simd128`, and the control-flow analysis in `src/jit_cfg.clvr`.

## Instruction sequences

| Wasm | ARM64 | x86_64 |
|---|---|---|
| `i64.add128` | `ADDS lo, alo, blo ; ADC hi, ahi, bhi` | `ADD lo, blo ; ADC hi, bhi` |
| `i64.sub128` | `SUBS lo, alo, blo ; SBC hi, ahi, bhi` | `SUB lo, blo ; SBB hi, bhi` |
| `i64.mul_wide_u` | `MUL lo, a, b ; UMULH hi, a, b` | `MOV rdx, a ; MULX hi, lo, b` |
| `i64.mul_wide_s` | `MUL lo, a, b ; SMULH hi, a, b` | `IMUL b` (rdx:rax), `MOV hi, rdx ; MOV lo, rax` |

- **Operands stay where they are.** An operand already in a register is used in place, the constant 0
  is `XZR` on ARM64, and on x86_64 a constant that fits a sign-extended imm32 is an immediate of
  `ADD` / `ADC` / `SUB` / `SBB` (`0x81` / `0x83` forms).
- **Results land where the next instruction wants them.** When the two instructions that follow are
  `local.set hi ; local.set lo` and both locals live in general registers, the results are written to
  those registers directly (on x86_64 for every instruction but `mul_wide_s`). Otherwise they go to
  free operand registers, and below the register stack to frame slots.
- **Nothing between the flag-setting instruction and `ADC` / `SBB` touches the flags.** On x86_64 the
  high operands are loaded with `MOV` (a constant is never materialised with `XOR`); on ARM64 none of
  `MOV`, `LDR`, `MOVZ`, `MOVK`, `MADD`, `EXTR`, `UBFM` or `FMOV` sets NZCV.
- **`MULX` leaves the flags and `rax` alone.** It needs one operand in `rdx`. When the operand at
  stack position 3 (canonical register `rdx`) is one of the two factors, it stays there. A live value
  in `rdx` is parked in `r11` and restored. `MULX` is BMI2, which the x86_64 JIT already requires for
  `SHLX` / `SARX` / `SHRX` and `RORX`.
- **Signed products use one-operand `IMUL`.** `rax` and `rdx` are parked with `XCHG` when they hold a
  live value that is not a factor.

### The schedules

Every combination of operand registers and destinations is legal: an operand can be the register a
result goes to, both operands can be the same register, a result local can also be an operand. The
order of the two instructions, and whether a temporary is needed, is chosen by three pure functions
that the laws cover for every register assignment:

- `waMulPlan(ra, rb, d0, d1)` (ARM64 multiply): high half first when `d1` is not an operand, low half
  first when `d0` is not, otherwise `MUL` into a free scratch register (`x15`, `x16`, `x17`), then
  `UMULH` / `SMULH`, then `MOV`.
- `waAddPlan(d0, d1, hiRegs)` (ARM64 add / sub): `ADDS` / `SUBS` writes the low half before the high
  operands are read. If `d0` is a register that reading them depends on, the low half goes to a
  scratch register and is moved after `ADC` / `SBC`.
- `waLoadPair(busy, xRegs, yRegs)`: picks scratch registers for loading two operands so that loading
  the second one never overwrites a register the first one is read from.

On x86_64 the fused add / sub (`[MOV hl, alo] ; ADD hl, blo ; [MOV hh, ahi] ; ADC hh, bhi` straight
into the locals' homes) is used when `hl` holds no other operand and `hh` does not hold `bhi`
(`waX86AddFusedOk`); otherwise the results are computed in operand registers and copied.

### x86_64: register caches

The x86 Tier-1 compiler caches values in registers: a spilled local's copy, a common subexpression,
the last stored or global value. These caches are invalidated only through `xKillReg`; `xMov64`,
`xAluRR` and `xAluRI` do not invalidate them. Every register the wide lowering writes is therefore
killed at the write. The fuzzer found two bugs here before this rule was applied everywhere:

1. `mul_wide_u` fused onto locals while a read of a result local was still pending. The pending read
   was flushed after deciding whether `rdx` was live, and the flush itself put the local into `rdx`.
   1,033 disagreements in one run. The flush now happens first.
2. A local cached in `rdx` was read by `SBB` after `SUB` had overwritten `rdx`: `mov rdx, [rsp] ;
   sub rdx, rbx ; sbb rcx, rdx`. About 1,000 disagreements. Fixed by `xKillReg` after every write,
   and by loading `rdx` before `MULX`'s other source.

`xSimOp` (the x86 register-pressure simulation) records the registers each product writes: `rdx` for
`mul_wide_u`, `rax` and `rdx` for `mul_wide_s`. A local, global or constant that is live across the
instruction is therefore never homed in them.

## What was there before

The task description assumed that wide arithmetic fell back to the interpreter. That was true only of
the older build in `~/lsbench/cw` on the benchmark host. It predates the SIMD compilers: its
`vm_compile` marks every module that uses `simd128` as interpreter-only, and the libsodium wide builds
use `simd128`, so every function ran in the interpreter (`--stats`: `mode=interp native=0`). It
already lowered the wide instructions in both Tier-1 compilers.

At `79e6525` (the base of this branch), `vm_compile` already lowered the four instructions
(`src/vm_compile.clvr`), and both Tier-1 compilers had a basic lowering. It computed the results in
fixed registers (`x15` / `x17` on ARM64) and moved them, never wrote into locals directly, and
exchanged `rax` and `rdx` around every x86 product. It sent the whole function to the interpreter
in two cases:

- on ARM64, when an operand already sat in `x15`;
- on x86_64, when an `add128` / `sub128` reached past the six operand registers.

This branch replaces that lowering. The "before" column of the benchmarks below is therefore the
interpreter, and `79e6525` is reported separately.

## Branch hints, SIMD + wide, several memories

- The `metadata.code.branch_hint` section is checked by the validator (`src/validator.clvr`) and has
  no effect on compilation. Functions with hints compile natively on both targets; the fuzzer and the
  `test_wasm3.py` branch-hint cases run them.
- A function that uses `simd128` and wide arithmetic goes to the SIMD compiler, which lowers the wide
  instructions itself. About a quarter of the fuzzer's functions mix both.
- Modules with several memories, or with `memory64`, are still declined at module level by both JITs
  (`vmMemExtended` in `src/arm64_fn.clvr` and `src/x86_64_emit.clvr`) and run in the interpreter.
  This lowering does not change that.

## Laws

`src/jit_wide_laws.clvr`, 16 laws, all `proof by bv` (CaDiCaL refutation re-checked by the Clever
kernel), 0 failed and 0 vacuous under `clever laws --vacuity`. The arithmetic itself (128-bit
add / sub, the carry and borrow flag models, the halves of the wide product, the `MUL` / `UMULH` /
`SMULH` / `F7 /4 /5` encodings) is proved in `src/wasm3_laws.clvr` and not repeated.

Schedules are checked on a model of the register file. Register `r` starts out holding the tag `r`,
and each emitted instruction writes either its own tag or, for a `MOV`, what it reads. A law states
that each instruction reads the value the Wasm dataflow prescribes, that the destinations end with
the low and high results, and that no other register except the scratch registers changes. A
schedule that read a register after overwriting it would read a different tag, so every
read-after-write hazard is excluded for every assignment of registers, aliasing included.

| Law | States |
|---|---|
| `jw_arm_free_sound` | `waArmFree` returns a scratch register outside the mask, or 31 exactly when all three are in it |
| `jw_load_pair_sound` | `waLoadPair`'s registers avoid each other, the busy set and the other operand's reads, and exist when no operand reads a scratch register |
| `jw_mul_plan_total` | `waMulPlan` is one of three plans; plan 2's temporary is a scratch register distinct from operands and destinations |
| `jw_add_plan_sound` | the register receiving `ADDS` / `SUBS` is never read by the high half and differs from `d1` |
| `jw_arm_mul_schedule` | the ARM64 multiply sequence, every plan and aliasing, on the register-file model |
| `jw_arm_add_schedule` | the ARM64 add / sub sequence with loads, `ADDS`, `ADC`, `MOV`, on the register-file model |
| `jw_arm_add_schedule_total` | the add / sub fallback guard is unreachable when no operand is read from a scratch register |
| `jw_x86_opreg_distinct` | the six operand registers are distinct, never `r10` / `r11` / `rsp`; position 0 is `rax`, position 3 is `rdx` |
| `jw_x86_mulx_positions` | the factor loaded into `rdx` is one of the two operands, the one already there if either is; the other factor is never at position 3, so loading `rdx` cannot overwrite it |
| `jw_x86_imul_result_moves` | after `IMUL`, `MOV hi, rdx ; MOV lo, rax` leaves both halves in place for every shallow position and changes no register but the destinations, `rax` and `rdx` |
| `jw_x86_add_fused_schedule` | the fused x86 add / sub into the locals' homes, register or memory operands, on the register-file model |
| `jw_enc_x86_mulx` | the VEX encoding of `MULX` against the SDM field layout |
| `jw_enc_x86_golden` | seven byte strings (`MULX`, `ADC`, `SBB`, `XCHG`) checked against `objdump` |
| `jw_x86_imm_sext_exact` | the imm8 and imm32 fit tests are exact: a constant passes exactly when sign-extending the encoded immediate gives it back |
| `jw_x86_adc_sbb_imm` | `ADD ; ADC hi, imm32` and `SUB ; SBB hi, imm32` compute the high half of `add128` / `sub128` |
| `jw_arm_zero_operand` | 0 as `XZR`: the 128-bit add / sub of 0, and the `ADDS` / `ADC` encodings with `Rm = 31` |

## Running the checks

```
python3 tests/conformance/test_jit_wide_arith.py                  # 103,680 calls, ARM64 or x86_64
python3 tests/conformance/test_jit_wide_arith.py --engines 150 --wasmtime PATH --node PATH
python3 tests/conformance/test_jit_wide_arith.py --only none --bench
clever prove src/jit_wide_laws.clvr -o src/jit_wide_laws.proofs.json
clever laws src/jit_wide_laws.clvr --vacuity
```

The suite builds its modules itself and needs no WebAssembly tools. Every call goes through
`jit_test --batch --require-native`, which compares the trap code, the results, linear memory and the
globals of the JIT and the interpreter bit for bit; the results must also equal the Python oracle. The
exit status is 0 only if there are no disagreements and every function ran native code.

## Results

Measured on 2026-12-16 with the CleverLang build in `cleverlang-032-switch`. `src/jit_api.clvr`,
`src/jit_x86_64_api.clvr` and `src/api.clvr` compile with `--require-noabort` and have 0 trap sites
under `clever checks`; the new sources have 0 `unsafe`, 0 heap constructs and emit no fused
multiply-add.

### Differential tests

| Check | Apple M5 Max | AMD Zen 5 |
|---|---|---|
| `test_jit_wide_arith.py`, 103,680 calls per seed | 5 seeds, 518,400 calls, 0 disagreements | 7 seeds, 725,760 calls, 0 disagreements |
| `--engines 150`, 105,000 calls hashed per engine | V8: 150 / 150 modules agree | Wasmtime and V8: 150 / 150 modules agree |
| `test_wasm3.py` (12,662 wide, 764 branch-hint, 11,497 SIMD calls) | 27,370 / 27,370 | 27,345 / 27,370 (see below) |
| scalar JIT differential suites | `run_jit_diff.py`: 65,657 calls, 0 disagreements | `run_jit_x86_64_diff.py`: 76,583; `run_jit_x86_64_loop_diff.py`: 85,894; 0 disagreements |
| `test_jit_simd128_diff.py` | 44,214 calls, 0 disagreements | 44,214 calls, 0 disagreements |
| libsodium known-answer tests, wide builds | 103 / 106, every function native | 103 / 106, every function native |

There was no Wasmtime on the Mac, so the Wasmtime comparison ran on Zen 5 only. V8 has no
wide-arithmetic: its twin module calls a plain `i64` implementation of each instruction.

The 25 `test_wasm3.py` disagreements on Zen 5 are all in `simd_flow`, and `79e6525` shows the same 25.
They come from the x86 SIMD compiler and existed before this branch. The three libsodium tests that
fail (`sodium_utils2`, `sodium_utils3`, `sodium_utils4`) abort on purpose: they test misuse
detection, and every engine in the harness reports them the same way.

### libsodium, Zen 5

16 libsodium tests from the harness in `~/lsbench`, built for wide-arithmetic: the curve tests that
use it most (`core_ed25519` has 2,253 wide instructions), and the box, key exchange, KEM and
ChaCha20 / Poly1305 tests. Time per iteration in ms, median of 5 runs (3 for the old
build), pinned to one core.

- "Old build" is the build in `~/lsbench/cw`, where every function runs in the interpreter (see
  [What was there before](#what-was-there-before)). It ran the 3-iteration builds of the tests; the
  others ran the 100-iteration builds.
- Wasmtime is the harness's 48.0.11, run with `-W wide-arithmetic=y`.
- Native C is the harness's native build of the same tests.

| Test | native C | Wasmtime | this JIT | 79e6525 | old build (interpreter) | JIT / native | Wasmtime / native | gain vs 79e6525 | vs old build |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| core_ed25519 | 139 | 147 | 158 | 177 | 15796 | 1.13 | 1.06 | +12.1% | 100x |
| core_ed25519_h2c | 0.311 | 0.35 | 0.384 | 0.401 | 38.9 | 1.24 | 1.13 | +4.2% | 101x |
| ed25519_convert | 15.5 | 17.1 | 17.9 | 20.3 | 1938 | 1.15 | 1.11 | +13.9% | 109x |
| scalarmult_ed25519 | 0.455 | 0.481 | 0.506 | 0.61 | 53.3 | 1.11 | 1.06 | +20.6% | 105x |
| core_ristretto255 | 255 | 277 | 298 | 344 | 30259 | 1.17 | 1.09 | +15.4% | 102x |
| core_ristretto255_h2c | 0.0968 | 0.121 | 0.124 | 0.133 | 11.6 | 1.29 | 1.25 | +6.7% | 93x |
| sign | 101 | 111 | 120 | 148 | 12769 | 1.19 | 1.10 | +22.8% | 106x |
| scalarmult_ristretto255 | 0.736 | 0.786 | 0.818 | 1.02 | 88.5 | 1.11 | 1.07 | +24.1% | 108x |
| box_seal | 0.302 | 0.322 | 0.351 | 0.413 | 38.2 | 1.16 | 1.07 | +17.7% | 109x |
| box | 0.109 | 0.0566 | 0.0628 | 0.0733 | 6.48 | 0.57 | 0.52 | +16.8% | 103x |
| kx | 0.373 | 0.332 | 0.365 | 0.427 | 38.4 | 0.98 | 0.89 | +16.8% | 105x |
| scalarmult | 0.126 | 0.103 | 0.113 | 0.133 | 12 | 0.90 | 0.82 | +17.0% | 106x |
| kem_xwing | 0.833 | 1.35 | 1.32 | 1.41 | 155 | 1.58 | 1.62 | +6.7% | 118x |
| secretbox | 0.00111 | 0.0011 | 0.00102 | 0.00106 | 0.118 | 0.92 | 0.99 | +3.9% | 116x |
| onetimeauth | 0.00019 | 0.00029 | 0.00024 | 0.00027 | 0.0297 | 1.26 | 1.53 | +12.5% | 124x |
| aead_chacha20poly1305 | 0.0446 | 0.073 | 0.0701 | 0.0739 | 7.45 | 1.57 | 1.64 | +5.5% | 106x |
| geometric mean | | | | | | 1.12 | 1.08 | +13.4% | 107x |

The JIT is 12% slower than native C and 4% slower than Wasmtime (geometric means), down from 27% and
18% at `79e6525`.

### libsodium, M5 Max

Same tests. There is no native C build or Wasmtime on the Mac. The machine was shared with other work,
so `79e6525` and this branch ran alternately, 15 times each. "Faster in" counts the pairs that the new
code won. The interpreter column is the median of 3 runs at a load of 8 to 13 and is only approximate.

| Test | this JIT | 79e6525 | interpreter | gain vs 79e6525 | faster in | vs interpreter |
|---|---:|---:|---:|---:|---:|---:|
| core_ed25519 | 124 | 134 | 7311 | +7.4% | 14/15 | 59x |
| core_ed25519_h2c | 0.297 | 0.309 | 21.8 | +4.2% | 15/15 | 73x |
| ed25519_convert | 11.7 | 12.8 | 1080 | +9.6% | 15/15 | 92x |
| scalarmult_ed25519 | 0.331 | 0.365 | 23.9 | +10.2% | 15/15 | 72x |
| core_ristretto255 | 191 | 211 | 11335 | +10.1% | 15/15 | 59x |
| core_ristretto255_h2c | 0.0873 | 0.0946 | 4.78 | +8.4% | 15/15 | 55x |
| sign | 87.9 | 95.1 | 5319 | +8.1% | 14/15 | 60x |
| scalarmult_ristretto255 | 0.523 | 0.576 | 35.3 | +10.3% | 15/15 | 68x |
| box_seal | 0.233 | 0.246 | 15.2 | +5.7% | 15/15 | 65x |
| box | 0.0412 | 0.0437 | 2.48 | +6.1% | 15/15 | 60x |
| kx | 0.242 | 0.256 | 14.9 | +6.1% | 15/15 | 62x |
| scalarmult | 0.0738 | 0.0783 | 4.76 | +6.1% | 15/15 | 64x |
| kem_xwing | 0.866 | 0.871 | 76.1 | +0.7% | 14/15 | 88x |
| secretbox | 0.00094 | 0.00102 | 0.057 | +8.5% | 10/15 | 61x |
| onetimeauth | 0.0002 | 0.00022 | 0.0133 | +10.0% | 11/15 | 67x |
| aead_chacha20poly1305 | 0.0675 | 0.0706 | 3.73 | +4.5% | 10/15 | 55x |
| geometric mean | | | | +7.2% | | 66x |

### Kernels

`test_jit_wide_arith.py --only none --bench`, ns per iteration, two runs each (they agree within 3%).

| Kernel | M5 Max | 79e6525 | Zen 5 | 79e6525 |
|---|---:|---:|---:|---:|
| GF(2^255-19) multiplication, radix 2^51 | 7.5 | 9.5 | 14.6 | 15.8 |
| 256 x 256 -> 512-bit product | 4.7 | 7.5 | 8.3 | 12.0 |
| signed 128-bit dot product | 237 | 295 | 506 | 508 |
