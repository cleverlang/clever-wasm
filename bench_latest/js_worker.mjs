import fs from "node:fs";
import process from "node:process";

const [, , wasmPath, exportName, argStr, itersStr, warmupMsStr] = process.argv;
const arg = Number(argStr) | 0;
const iters = Number(itersStr);
const warmupNs = BigInt(Number(warmupMsStr)) * 1_000_000n;

const nowNs = () => process.hrtime.bigint();
const bytes = fs.readFileSync(wasmPath);
const mod = new WebAssembly.Module(bytes);
const inst = new WebAssembly.Instance(mod);
const fn = inst.exports[exportName];
if (typeof fn !== "function") {
  throw new Error(`missing export ${exportName}`);
}

let warm = fn(arg) >>> 0;
const tEnd = nowNs() + warmupNs;
while (nowNs() < tEnd) {
  warm = fn(arg) >>> 0;
}

const samples = new Array(iters);
let last = warm;
for (let i = 0; i < iters; i++) {
  const t0 = nowNs();
  last = fn(arg) >>> 0;
  const t1 = nowNs();
  samples[i] = Number(t1 - t0);
}
samples.sort((a, b) => a - b);
const med = samples[iters >> 1];
console.log(`ns=${med} res=${last} warm=${warm}`);
