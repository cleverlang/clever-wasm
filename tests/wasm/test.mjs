// Wasm-in-Wasm Self-Host Verification Test for `dist/clever_wasm.wasm`.
//
// Proves:
//   1. `dist/clever_wasm.wasm` has 0 imports (`WebAssembly.Module.imports === []`).
//   2. `dist/clever_wasm.wasm` validates guest `.wasm` modules (valid + invalid) INSIDE Wasm.
//   3. `dist/clever_wasm.wasm` loads and executes guest `.wasm` modules INSIDE Wasm
//      (fib, arithmetic, memory ops, INT_MIN/-1 trap, OOB memory trap, fuel exhaustion).
//   4. Self-validation: `dist/clever_wasm.wasm` validates ITS OWN own binary INSIDE Wasm!

import fs from "node:fs";
import path from "node:path";
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import os from "node:os";

const repoRoot = path.resolve(path.dirname(new URL(import.meta.url).pathname), "../..");
const wasmPath = path.join(repoRoot, "dist/clever_wasm.wasm");
const selfBytes = fs.readFileSync(wasmPath);

const mod = new WebAssembly.Module(selfBytes);
const imports = WebAssembly.Module.imports(mod);
assert.equal(imports.length, 0, `Expected 0 Wasm imports, got ${imports.length}`);

// Instantiate with completely empty import object!
const inst = new WebAssembly.Instance(mod, {});
const ex = inst.exports;
assert.ok(ex.memory instanceof WebAssembly.Memory, "memory export missing");
assert.equal(typeof ex.clever_wasm_validate, "function");
assert.equal(typeof ex.clever_wasm_load, "function");
assert.equal(typeof ex.clever_wasm_call, "function");
assert.equal(typeof ex.clever_wasm_run_one, "function");
assert.equal(typeof ex.clever_wasm_aot_emit_c, "function");

// Grow linear memory so we have ample scratch space above __heap_base for guest binaries,
// vmBuf (256 KiB), guest linear memory (128 KiB), and outRes.
const heapBase = Number(ex.__heap_base ? ex.__heap_base.value : 1100000);
const neededBytes = heapBase + 8 * 1024 * 1024;
const curBytes = ex.memory.buffer.byteLength;
if (curBytes < neededBytes) {
  const growPages = Math.ceil((neededBytes - curBytes) / 65536);
  ex.memory.grow(growPages);
}

// Helper: compile WAT snippet to Wasm bytes using wabt `wat2wasm`
function watToWasm(wat) {
  const td = fs.mkdtempSync(path.join(os.tmpdir(), "cw-selfhost-"));
  const inF = path.join(td, "g.wat");
  const outF = path.join(td, "g.wasm");
  fs.writeFileSync(inF, wat);
  execFileSync("wat2wasm", [inF, "-o", outF]);
  const bytes = fs.readFileSync(outF);
  fs.rmSync(td, { recursive: true, force: true });
  return bytes;
}

// Arena allocator inside clever_wasm.wasm's exported linear memory (8-byte aligned)
let arenaPtr = (heapBase + 63) & ~63;
function allocBytes(len) {
  const p = arenaPtr;
  arenaPtr = (arenaPtr + len + 63) & ~63;
  return p;
}
function resetArena() {
  arenaPtr = (heapBase + 63) & ~63;
}

function validateInWasm(guestBytes) {
  resetArena();
  const p = allocBytes(guestBytes.length);
  new Uint8Array(ex.memory.buffer, p, guestBytes.length).set(guestBytes);
  return ex.clever_wasm_validate(p, BigInt(guestBytes.length)) >>> 0;
}

function runOneInWasm(guestBytes, funcIdx, arg0, nArgs, fuel) {
  resetArena();
  const pGuest = allocBytes(guestBytes.length);
  new Uint8Array(ex.memory.buffer, pGuest, guestBytes.length).set(guestBytes);

  const vmWords = 712224 + 65536; // the documented minimum plus code
  const pVm = allocBytes(vmWords * 8);
  new Uint8Array(ex.memory.buffer, pVm, vmWords * 8).fill(0);

  const guestMemLen = 131072; // 2 pages = 128 KiB
  const pMem = allocBytes(guestMemLen);
  new Uint8Array(ex.memory.buffer, pMem, guestMemLen).fill(0);

  const pOut = allocBytes(64);
  new BigUint64Array(ex.memory.buffer, pOut, 8).fill(0n);

  const status = ex.clever_wasm_run_one(
    pGuest, BigInt(guestBytes.length),
    pVm, BigInt(vmWords),
    pMem, BigInt(guestMemLen),
    funcIdx >>> 0,
    BigInt(arg0),
    nArgs >>> 0,
    BigInt(fuel),
    pOut, 8n
  ) >>> 0;

  const res = new BigUint64Array(ex.memory.buffer, pOut, 8)[0];
  const fuelRem = ex.clever_wasm_fuel_remaining(pVm, BigInt(vmWords));
  return { status, res, fuelRem };
}

console.log("=== Wasm-in-Wasm Self-Host Suite (Node " + process.version + ") ===");
console.log(`  clever_wasm.wasm: ${selfBytes.length} bytes, 0 imports, version=0x${(ex.clever_wasm_version() >>> 0).toString(16)}`);

// 1. Self-validation: clever_wasm.wasm validates ITSELF inside Wasm!
const selfRc = validateInWasm(selfBytes);
assert.equal(selfRc, 0, `Self-validation of clever_wasm.wasm failed with code ${selfRc}`);
console.log("  [PASS] self-validation: clever_wasm.wasm validated its own binary (status=0)!");

// 2. Reject malformed binaries inside Wasm
const badMagic = Uint8Array.from([0x00, 0x61, 0x73, 0x6e, 0x01, 0x00, 0x00, 0x00]);
assert.equal(validateInWasm(badMagic), 101, "bad magic should return ERR_BAD_MAGIC (101)");
const badVer = Uint8Array.from([0x00, 0x61, 0x73, 0x6d, 0x02, 0x00, 0x00, 0x00]);
assert.equal(validateInWasm(badVer), 102, "bad version should return ERR_BAD_VERSION (102)");
const truncated = Uint8Array.from([0x00, 0x61, 0x73]);
assert.equal(validateInWasm(truncated), 100, "truncated should return ERR_TRUNCATED (100)");
console.log("  [PASS] malformed binaries rejected cleanly inside Wasm");

// 3. Execute recursive Fibonacci(20) == 6765 inside Wasm-in-Wasm!
const fibWasm = watToWasm(`(module
  (func $fib (export "fib") (param $n i32) (result i32)
    (if (result i32) (i32.lt_s (local.get $n) (i32.const 2))
      (then (local.get $n))
      (else
        (i32.add
          (call $fib (i32.sub (local.get $n) (i32.const 1)))
          (call $fib (i32.sub (local.get $n) (i32.const 2)))))))
)`);
assert.equal(validateInWasm(fibWasm), 0);
const fibRes = runOneInWasm(fibWasm, 0, 20, 1, 2_000_000);
assert.equal(fibRes.status, 0);
assert.equal(fibRes.res, 6765n);
console.log(`  [PASS] Wasm-in-Wasm fib(20) = ${fibRes.res} (fuel remaining: ${fibRes.fuelRem})`);

// 4. Execute linear memory store/load + data segment inside Wasm-in-Wasm!
const memWasm = watToWasm(`(module
  (memory 1 2)
  (data (i32.const 16) "\\2a\\00\\00\\00")
  (func (export "f") (param $off i32) (result i32)
    (i32.store (i32.const 64) (i32.add (i32.load (local.get $off)) (i32.const 100)))
    (i32.load (i32.const 64)))
)`);
const memOk = runOneInWasm(memWasm, 0, 16, 1, 10000);
assert.equal(memOk.status, 0);
assert.equal(memOk.res, 142n);
const memOob = runOneInWasm(memWasm, 0, 65535, 1, 10000);
assert.equal(memOob.status, 4, "OOB load must return TRAP_MEM_OOB (4)");
console.log("  [PASS] Wasm-in-Wasm linear memory load/store (142) & OOB trap (status=4)");

// 5. Trapping INT32_MIN / -1 cleanly returns TRAP_INT_OVERFLOW (3) without trapping host Wasm!
const divWasm = watToWasm(`(module
  (func (export "d") (param $a i32) (result i32)
    (i32.div_s (local.get $a) (i32.const -1)))
)`);
const divTrap = runOneInWasm(divWasm, 0, 0x80000000, 1, 1000);
assert.equal(divTrap.status, 3, "INT32_MIN / -1 must return TRAP_INT_OVERFLOW (3)");
console.log("  [PASS] Wasm-in-Wasm INT32_MIN / -1 cleanly returned TRAP_INT_OVERFLOW (3)");

// 6. Infinite loop terminates deterministically with TRAP_OUT_OF_FUEL (5)!
const infWasm = watToWasm(`(module
  (func (export "spin") (result i32)
    (loop $L (br $L))
    (i32.const 0))
)`);
const infRes = runOneInWasm(infWasm, 0, 0, 0, 5000);
assert.equal(infRes.status, 5, "infinite loop must return TRAP_OUT_OF_FUEL (5)");
assert.equal(infRes.fuelRem, 0n);
console.log("  [PASS] Wasm-in-Wasm infinite loop halted deterministically (TRAP_OUT_OF_FUEL=5)");

console.log("=== ALL WASM-IN-WASM SELF-HOST TESTS PASSED ===");
