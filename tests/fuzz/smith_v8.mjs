// V8 side of tools/wasm_smith_fuzz.py: node --experimental-wasm-exnref smith_v8.mjs <plan.json>
//
// Plan: [{id, path, only_validate, imports: [[module, name, params, results]], memory0, globals:
// [[name, type]], calls: [[call id, export, params, results, [argument bits as hex]]]}]. Types are
// one letter: i l f d (numbers), r (reference: only null is passed, only null-ness is compared).
// Prints one JSON object per module, then one per call. Every call runs on a fresh instance.
import { readFileSync } from "node:fs";
import { crc32 } from "node:zlib";

const dv = new DataView(new ArrayBuffer(8));
const fromBits = (t, h) => {
  const b = BigInt("0x" + h);
  if (t === "i") return Number(BigInt.asIntN(32, b));
  if (t === "l") return BigInt.asIntN(64, b);
  if (t === "r") return null;
  dv.setBigUint64(0, b, true);
  return t === "f" ? dv.getFloat32(0, true) : dv.getFloat64(0, true);
};
const toBits = (t, v) => {
  if (t === "i") return BigInt(v >>> 0);
  if (t === "l") return BigInt.asUintN(64, v);
  if (t === "r") return v === null ? "null" : "ref";
  if (t === "f") { dv.setFloat32(0, v, true); return Number.isNaN(v) ? 0x7fc00000n : BigInt(dv.getUint32(0, true)); }
  dv.setFloat64(0, v, true);
  return Number.isNaN(v) ? 0x7ff8000000000000n : dv.getBigUint64(0, true);
};
const show = (t, v) => { const b = toBits(t, v); return typeof b === "string" ? b : b.toString(16); };

// A trap raised by the host must not be catchable by wasm `catch_all`: raise a real wasm trap.
const trapper = new WebAssembly.Instance(new WebAssembly.Module(new Uint8Array([
  0, 97, 115, 109, 1, 0, 0, 0, 1, 4, 1, 96, 0, 0, 3, 2, 1, 0, 7, 5, 1, 1, 116, 0, 0, 10, 5, 1, 3, 0, 0, 11])));

const hostFn = (ordinal, params, results) => (...args) => {
  let acc = ordinal + 1;
  for (let i = 0; i < params.length; i++) {
    const b = toBits(params[i], args[i]);
    acc = (Math.imul(acc, 31) + Number(BigInt.asUintN(32, b ^ (b >> 32n)))) >>> 0;
  }
  if ((acc & 63) === 63) trapper.exports.t();
  const out = [...results].map((t, i) => {
    const v = (acc + i) >>> 0;
    return t === "l" ? BigInt(v) : t === "i" ? v | 0 : v & 0xffff;
  });
  return results.length === 0 ? undefined : results.length === 1 ? out[0] : out;
};

const errorText = (e) =>
  e instanceof WebAssembly.Exception ? "exception" : `${e?.constructor?.name}: ${String(e?.message).slice(0, 160)}`;

for (const m of JSON.parse(readFileSync(process.argv[2], "utf8"))) {
  const bytes = readFileSync(m.path);
  const valid = WebAssembly.validate(bytes);
  const head = { id: m.id, valid };
  if (m.only_validate || !valid) {
    if (!valid) try { new WebAssembly.Module(bytes); } catch (e) { head.error = errorText(e); }
    console.log(JSON.stringify(head));
    continue;
  }
  const module = new WebAssembly.Module(bytes);
  const imports = {};
  m.imports.forEach(([mod, name, p, r], k) => { (imports[mod] ??= {})[name] = hostFn(k, p, r); });
  try { new WebAssembly.Instance(module, imports); } catch (e) { head.start = errorText(e); }
  console.log(JSON.stringify(head));
  if (head.start) continue;
  for (const [cid, name, params, results, args] of m.calls) {
    const inst = new WebAssembly.Instance(module, imports);
    const out = { call: cid };
    try {
      const r = inst.exports[name](...args.map((h, i) => fromBits(params[i], h)));
      const list = results.length === 0 ? [] : results.length === 1 ? [r] : [...r];
      out.res = list.map((v, i) => show(results[i], v));
    } catch (e) {
      out.error = errorText(e);
    }
    if (m.memory0 !== null) {
      const buf = new Uint8Array(inst.exports[m.memory0].buffer);
      out.pages = buf.length / 65536;
      out.mem = buf.length ? crc32(buf).toString(16) : "0";
    }
    out.globals = m.globals.map(([g, t]) => show(t, inst.exports[g].value));
    console.log(JSON.stringify(out));
  }
}
