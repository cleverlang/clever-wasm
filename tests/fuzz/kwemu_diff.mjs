// Differential test of the kwemu region compiler (jit/unkernel_kwemu_jit.c) against V8.
//
//   node tests/fuzz/kwemu_diff.mjs KERNEL.wasm [--seed N] [--modules N] [--cases N] [--pack FILE] [--keep FILE] [--only ID]
//
// V8 runs every module with the functions of the unmodified kernel image in its table, so that a
// guest FP instruction's slow path is kwemu's own interpreter. The modules are random ones in the
// shape kwemu emits (gen), or real ones from a profile of the runner (--pack: cpuN.pack, written
// with CW_KWEMU_PROFILE). out/kwemu_diff runs them natively from the same random states and
// compares the result, struct x, the guest's memory and every cell of struct kw_cpu involved.
import { execFileSync, spawnSync } from 'node:child_process';
import { closeSync, openSync, readFileSync, readSync, fstatSync, writeFileSync, unlinkSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const argv = process.argv.slice(2);
const kernel = argv[0];
const opt = (name, d) => { const i = argv.indexOf('--' + name); return i < 0 ? d : argv[i + 1]; };
let seed = BigInt(opt('seed', 1));
const nmodules = +opt('modules', 200), ncases = +opt('cases', 24), pack = opt('pack'), only = opt('only'), small = argv.includes('--small');

const X = 0x20000000, CPU = 0x22000000, DATA = 0x28000000, WORD = 0x24000000, DATA_BYTES = 8 << 12, X_BYTES = 1024;
const VA = 0x5555_0000_0000n, M64 = (1n << 64n) - 1n;
const rnd64 = () => { // splitmix64
  seed = (seed + 0x9e3779b97f4a7c15n) & M64;
  let z = seed;
  z = ((z ^ (z >> 30n)) * 0xbf58476d1ce4e5b9n) & M64;
  z = ((z ^ (z >> 27n)) * 0x94d049bb133111ebn) & M64;
  return z ^ (z >> 31n);
};
const rnd = (n) => Number(rnd64() % BigInt(n));
const pick = (a) => a[rnd(a.length)];

const leb = (v) => { const o = []; for (;;) { const b = Number(v & 127n); v >>= 7n; if ((v === 0n && !(b & 64)) || (v === -1n && b & 64)) { o.push(b); return o; } o.push(b | 128); } };
const uleb = (v) => { const o = []; do { const b = v & 127; v >>>= 7; o.push(v ? b | 128 : b); } while (v); return o; };
const K = (v) => [0x42, ...leb(BigInt.asIntN(64, BigInt(v)))], k32 = (v) => [0x41, ...leb(BigInt(v | 0))];
const section = (id, body) => [id, ...uleb(body.length), ...body];
// ---- the kernel, for its interpreter ----
const memory = new WebAssembly.Memory({ initial: 16384, maximum: 65536, shared: true });
const bytes = new Uint8Array(memory.buffer), view = new DataView(memory.buffer), big = new BigUint64Array(memory.buffer);
function withStack(b) { // the first global, __stack_pointer, starts at 0: the kernel never ran
  for (let p = 8; p < b.length;) {
    const start = p, id = b[p++];
    let n = 0, s = 0, c;
    do { c = b[p++]; n += (c & 127) * 2 ** s; s += 7; } while (c & 128);
    if (id === 6) {
      const body = [...b.subarray(p, p + n)];
      if (body[1] !== 0x7e || body[2] !== 1 || body[3] !== 0x42 || body[4] !== 0) throw new Error('unexpected __stack_pointer');
      body.splice(4, 1, ...leb(0x1f000000n));
      return Buffer.concat([b.subarray(0, start), Buffer.from(section(6, body)), b.subarray(p + n)]);
    }
    p += n;
  }
}
const kmod = new WebAssembly.Module(withStack(readFileSync(kernel)));
const imports = {};
for (const i of WebAssembly.Module.imports(kmod)) {
  imports[i.module] ??= {};
  imports[i.module][i.name] = i.kind === 'memory' ? memory : () => { throw new Error('host call ' + i.name); };
}
const table = new WebAssembly.Instance(kmod, imports).exports.__indirect_function_table;
// other() and load_split() of kwemu_diff.c, as Wasm functions of type (i64 x 4) -> i64
const T = [0x60, 4, 0x7e, 0x7e, 0x7e, 0x7e, 1, 0x7e];
const wasm = (locals, body, env = false) => {
  const code = [...locals, ...body, 0x0b];
  const imp = env ? section(2, [2, 3, ...Buffer.from('env'), 6, ...Buffer.from('memory'), 2, 3, 0, ...uleb(65536),
    3, ...Buffer.from('env'), 5, ...Buffer.from('table'), 1, 0x70, 0, 0]) : [];
  return new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0, ...section(1, [1, ...T]), ...imp, ...section(3, [1, 0]),
    ...section(7, [1, 1, 102, 0, 0]), ...section(10, [1, ...uleb(code.length), ...code])]);
};
const instance = (b, env) => new WebAssembly.Instance(new WebAssembly.Module(b), env).exports.f;
const other = instance(wasm([0], [0x20, 2, ...K(0x9e3779b97f4a7c15n), 0x7e, 0x20, 3, 0x85, ...K(1), 0x84]));
const split = instance(wasm([0], [...K(DATA), 0x20, 2, ...K(0x3fff), 0x83, 0x7c, ...K(0), 0x20, 2, ...K(12), 0x88, ...K(1), 0x83, 0xa7, 0x1b]));
const jitFp = table.get(8350);
for (let i = 0; i < table.length; i++) if (i !== 8350) table.set(i, i === 8352 || i === 7804 ? split : other);
table.set(8350, jitFp);
table.set(7802, jitFp); // 7802 and 7804: the kernel for one CPU has them there

// ---- a reader for the module's code: its constants tell which state lets it run on ----
function scan(b) {
  let p = 8, out = [];
  const u = () => { let r = 0n, s = 0n; for (;;) { const c = b[p++]; r |= BigInt(c & 127) << s; s += 7n; if (c < 128) return Number(r); } };
  const s = () => { let r = 0n, n = 0n; for (;;) { const c = b[p++]; r |= BigInt(c & 127) << n; n += 7n; if (c < 128) return c & 64 ? r - (1n << n) : r; } };
  while (p < b.length) {
    const id = b[p++], n = u();
    if (id !== 10) { p += n; continue; }
    u(); u();
    for (let g = u(); g; g--) { u(); p++; }
    while (p < b.length) {
      const op = b[p++];
      const start = p - 1;
      let a = 0, c = 0n;
      if (op >= 2 && op <= 4) p++;
      else if (op === 12 || op === 13 || (op >= 32 && op <= 34)) a = u();
      else if (op === 14) { for (let k = u() + 1; k; k--) u(); }
      else if (op === 17 || op === 19) { u(); u(); }
      else if (op >= 0x28 && op <= 0x3e) { u(); a = u(); }
      else if (op === 65 || op === 66) c = s();
      else if (op === 67) p += 4;
      else if (op === 68) p += 8;
      else if (op === 28) { u(); p++; }
      else if (op === 252) a = u();
      else if (op === 253) {
        a = u();
        if (a <= 11 || (a >= 0x54 && a <= 0x5d)) { u(); c = BigInt(u()); if (a >= 0x54 && a <= 0x5b) p++; }
        else if (a === 12 || a === 13) p += 16;
        else if (a >= 21 && a <= 34) p++;
      } else if (op === 254) { a = u(); if (a === 3) p++; else { u(); c = BigInt(u()); } }
      out.push({ op, a, c, at: start });
    }
  }
  return out;
}

// A captured module, for V8: its memory import declared shared like the kernel's memory (kwemu
// leaves that to the host), and the wide multiplications, which this V8 may lack, as calls.
const mulWide = (signed) => { // (a, b) -> (low, high)
  const g = (l) => [0x20, l], lo = [...K(0xffffffffn), 0x83], hi = [...K(32), 0x88];
  const mid = [...g(0), ...hi, ...g(1), ...lo, 0x7e, ...g(0), ...lo, ...g(1), ...lo, 0x7e, ...hi, 0x7c, 0x22, 2, ...lo, ...g(0), ...lo, ...g(1), ...hi, 0x7e, 0x7c, 0x21, 3];
  const top = [...g(0), ...hi, ...g(1), ...hi, 0x7e, ...g(2), ...hi, 0x7c, ...g(3), ...hi, 0x7c];
  const fix = signed ? [...g(0), ...K(63), 0x87, ...g(1), 0x83, 0x7d, ...g(1), ...K(63), 0x87, ...g(0), 0x83, 0x7d] : [];
  const code = [1, 2, 0x7e, ...mid, ...g(0), ...g(1), 0x7e, ...top, ...fix, 0x0b];
  return instance(new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0, ...section(1, [1, 0x60, 2, 0x7e, 0x7e, 2, 0x7e, 0x7e]), ...section(3, [1, 0]),
    ...section(7, [1, 1, 102, 0, 0]), ...section(10, [1, ...uleb(code.length), ...code])]));
};
const wide = { muls: mulWide(true), mulu: mulWide(false) };
function forV8(b) {
  const at = scan(b).filter((i) => i.op === 252 && i.a >= 21).map((i) => i.at), out = [0, 97, 115, 109, 1, 0, 0, 0];
  let types = 0;
  for (let p = 8; p < b.length;) {
    const id = b[p++];
    let n = 0, s = 0, c;
    do { c = b[p++]; n += (c & 127) * 2 ** s; s += 7; } while (c & 128);
    const body = [...b.subarray(p, p + n)];
    for (const q of at) if (q >= p && q < p + n) { body[q - p] = 0x10; body[q - p + 1] -= 21; }
    if (id === 1 && at.length) { types = body[0]++; body.push(0x60, 2, 0x7e, 0x7e, 2, 0x7e, 0x7e); }
    if (id === 2) {
      const m = Buffer.from(body).indexOf('memory') + 7;
      if (m >= 7 && !(body[m] & 2)) body.splice(m, 2 + (body[m] & 1), 3, 0, ...uleb(65536));
      if (at.length) { body[0] += 2; for (const name of ['muls', 'mulu']) body.push(3, ...Buffer.from('env'), 4, ...Buffer.from(name), 0, ...uleb(types)); }
    }
    if (id === 7 && at.length) body[body.length - 1] += 2;
    out.push(id, ...uleb(body.length)); for (const v of body) out.push(v);
    p += n;
  }
  return new Uint8Array(out);
}

const put64 = (puts, addr, v) => puts.set(addr, [8, BigInt.asUintN(64, BigInt(v))]);
const put32 = (puts, addr, v) => puts.set(addr, [4, BigInt.asUintN(32, BigInt(v))]);

function state(ins) { // the cells of struct kw_cpu that the module reads
  const puts = new Map(), pcs = new Set();
  put64(puts, CPU + 9294208, CPU + 674064);
  put32(puts, CPU + 9292140, rnd(4) ? 1 << 20 : 0); // exits before a region wants to grow: 0 stops most chains
  put32(puts, CPU + 9292148, 0);
  put32(puts, CPU + 9292144, 1);
  put64(puts, CPU + 9427968, WORD + 8);
  put64(puts, CPU + 9427960, 0);
  // Where the regions' slots are in the table: 9 and 10 hold this module and the one before, so
  // that compiled code goes on to compiled code; the rest is other().
  for (let k = 0; k < 8; k += 2) put32(puts, CPU + 9292154 + 2 * k, k === 0 ? 8 | 9 << 16 : k === 2 ? 9 | 8 << 16 : rnd(8) | rnd(8) << 16);
  for (let i = 0; i + 4 < ins.length; i++) {
    if (ins[i].op === 32 && ins[i].a === 1 && ins[i + 1].op === 167 && ins[i + 2].op === 0x28 && ins[i + 3].op === 65 && ins[i + 4].op === 0x47)
      put32(puts, CPU + ins[i + 2].a, ins[i + 3].c); // this member's decode is still the one compiled
    if (ins[i].op === 66 && ins[i + 1].op === 33 && ins[i + 1].a === 4) pcs.add(BigInt.asUintN(64, ins[i].c));
  }
  for (const pc of pcs) { // some exits find their successor in the transfer cache
    if (rnd(3) === 0) continue;
    const h = Number(((pc >> 1n) ^ (pc >> 15n)) & 16383n), e = CPU + 674064 + h * 112 + (rnd(4) ? 0 : 56), slot = rnd(8);
    put64(puts, e, pc);
    put64(puts, e + 8, 0);
    put64(puts, e + 32, 0);
    put32(puts, e + 48, (rnd(8) ? 0x80000000 : 0) | slot);
    put32(puts, e + 52, rnd(4));
    puts.set(e + 36, [4, BigInt(256 + rnd(256)) << 16n]); // more than a side exit gives back
  }
  return { puts };
}

const edges = [0n, 1n, M64, 1n << 63n, (1n << 63n) - 1n, 0xffffffffn, 0x80000000n, 0x7fffffffn, 0x8000000000000001n, 0x100000000n, 0xffffffff00000000n, 2n, 0xfffn, 0x1000n];
const f64 = new Float64Array(1), f64b = new BigUint64Array(f64.buffer), f32 = new Float32Array(2), f32b = new BigUint64Array(f32.buffer);
const single = () => { const r = rnd(24); return r === 0 ? 0 : r === 1 ? -0 : r === 2 ? Infinity : r === 3 ? NaN : r === 4 ? 1e-42 : r === 5 ? 3e38 : r < 10 ? rnd(2000) - 1000 : (rnd(1 << 30) / (1 << 29) - 1) * 2 ** (rnd(40) - 20); };
function general() {
  const r = rnd(20);
  if (r < 8) return VA + BigInt(rnd(6 << 12) & ~(rnd(3) ? 15 : 0));
  if (r < 12) return BigInt(rnd(64));
  if (r < 14) return rnd64();
  if (r < 16) return rnd64() >> 32n;
  if (r < 17) return (M64 - BigInt(rnd(64))) & M64;
  return pick(edges);
}
function lane() {
  const r = rnd(16);
  if (r < 5) { f32[0] = single(); f32[1] = single(); return f32b[0]; }
  if (r < 8) { f64[0] = single(); return f64b[0]; }
  if (r < 10) { f32[0] = single(); f32[1] = 0; return f32b[0]; }
  if (r < 12) return rnd64();
  if (r < 13) return rnd(2) ? 0x7ff0000000000001n : 0x7f8000017fc00001n; // a signalling NaN
  if (r < 14) return rnd64() & 0x00ff00ff00ff00ffn;
  return pick(edges);
}

// ---- random modules ----
const G = (l) => [0x20, ...uleb(l)], S = (l) => [0x21, ...uleb(l)];
const at = (l) => [...G(l), 0xa7], L64 = (o) => [0x29, 3, ...uleb(o)], S64 = (o) => [0x37, 3, ...uleb(o)];
const V = (sub, ...rest) => [0xfd, ...uleb(sub), ...rest];
const XR = (r) => 37 + r, VR = (r) => 79 + r, NZCV = 12, NPC = 4, CODE = 5;

function gen() {
  const body = [], regs = small ? 3 : 4 + rnd(27), vregs = rnd(3) ? rnd(12) : 0;
  const members = !small && rnd(4) ? 1 + rnd(6) : 0;
  const g = () => G(XR(rnd(regs))), sg = () => S(XR(rnd(regs)));
  const word = () => pick([() => K(pick(edges)), () => K(rnd(4096)), () => K(rnd64()), g, g, g, g, g])();
  // Local 13..20, 21..24: kwemu's scratch
  function value(d) {
    if (d <= 0) return word();
    const bin64 = pick([0x7c, 0x7d, 0x7e, 0x83, 0x84, 0x85, 0x7c, 0x7d, 0x83]), r = rnd(26);
    if (r === 22) return [...K(0), ...value(d - 1), ...K(-1), 0x85, 0x84, ...K(0xffffffffn), 0x83]; // mvn w
    if (r === 23) return [...value(d - 1), ...word32(d - 1), 0xad, pick([0x83, 0x84, 0x85, 0x7c, 0x7d])];
    if (r === 24) return [...value(d - 1), ...K(-1), 0x85];
    if (r === 25) return [...value(d - 1), ...K(32), 0x86, ...K(32), 0x87, ...K(0xffffffffn), 0x83]; // sxtw, as a word
    if (r < 6) return [...value(d - 1), ...value(d - 1), bin64];
    if (r < 8) return [...value(d - 1), ...K(rnd(64)), pick([0x86, 0x87, 0x88, 0x8a, 0x89])];
    if (r === 8) return [...value(d - 1), ...value(d - 1), pick([0x86, 0x87, 0x88, 0x8a, 0x89])];
    if (r < 11) return [...value(d - 1), ...K(0xffffffffn), 0x83];
    if (r === 11) return [...value(d - 1), ...value(d - 1), ...bool(d - 1), 0x1b];
    if (r === 12) return [...bool(d - 1), 0xad];
    if (r === 13) return [...word32(d - 1), pick([0xac, 0xad])];
    if (r === 14) return [...value(d - 1), pick([0xc2, 0xc3, 0xc4, 0x79, 0x7a, 0x7b])];
    if (r === 15) return [...value(d - 1), ...K(32), 0x86];
    if (r === 16) return [...value(d - 1), ...K(rnd(64)), 0x88, ...K(pick([255, 0xff0, 0x3fff0, 1, 0xfff, 0x7fffffff])), 0x83];
    if (r === 17) return [...value(d - 1), ...K(0), ...value(d - 1), 0x7d, 0x7c]; // negation
    if (r === 18 && vregs) return [...G(VR(rnd(vregs))), ...V(0x1d, rnd(2))];
    if (r === 19) { const a = value(d - 1), n = 1 + rnd(63); return [...a, ...K(n), 0x86, ...value(d - 1), ...K(64 - n), 0x88, 0x84]; }
    return [...value(d - 1), ...K(pick([1, 8, 16, -1, -8, 4096, 0xfff])), 0x7c];
  }
  function word32(d) {
    if (d <= 0) return [...g(), 0xa7];
    const r = rnd(12);
    if (r > 9) return [...word32(d - 1), ...k32(-1), 0x73];
    if (r < 5) return [...word32(d - 1), ...word32(d - 1), pick([0x6a, 0x6b, 0x6c, 0x71, 0x72, 0x73])];
    if (r < 7) return [...word32(d - 1), ...k32(rnd(32)), pick([0x74, 0x75, 0x76, 0x77, 0x78])];
    if (r === 7) return [...word32(d - 1), pick([0xc0, 0xc1, 0x67, 0x68, 0x69])];
    if (r === 8) return bool(d - 1);
    return [...value(d - 1), 0xa7];
  }
  function bool(d) {
    const r = rnd(12);
    if (r < 2 && d > 0) return [...bool(d - 1), ...bool(d - 1), pick([0x71, 0x72])];
    if (r === 2) return [...value(d - 1), 0x50];
    if (r === 3) return [...word32(d - 1), ...word32(d - 1), 0x46 + rnd(10)];
    if (r === 4 && d > 0) return [...bool(d - 1), 0x45];
    if (r === 5) return [...value(d - 1), ...K(1n << BigInt(rnd(64))), 0x83, ...K(0), pick([0x51, 0x52])];
    if (r === 6) return [...K(pick([0xf0f0, 0x0f0f, 0xcccc, 0x3333, 0xff00, 0xff, 0xaaaa, 0x5555, 0x0c0c, 0xf3f3, 0xaa55, 0x55aa, 0x0a05, 0xf5fa])), ...G(NZCV), ...K(28), 0x88, 0x88, 0xa7, ...k32(1), 0x71];
    if (r === 7 && vregs) return [...G(VR(rnd(vregs))), ...V(pick([0x53, 0x63, 0x83, 0xa3, 0xc3]))];
    return [...value(d - 1), ...value(d - 1), 0x51 + rnd(10)];
  }
  // As alu.zig's materialise(): R, A, B in 21..23
  function setflags() {
    const w = rnd(2), kind = rnd(3), kb = rnd(3) === 0 ? pick([0n, 1n, 5n, 4095n, 1n << 63n, M64, 0xffffffffn, 4096n]) : null;
    const up = w ? [...K(32), 0x86] : [];
    const konst = kb === null ? null : w ? (kb << 32n) & M64 : kb;
    const A = G(21), B = konst === null ? G(22) : K(konst), R = G(23), out = [];
    out.push(...g(), ...up, ...S(21), ...g(), ...up, ...S(22));
    out.push(...A, ...B, kind === 0 ? 0x7d : kind === 1 ? 0x7c : 0x83, ...S(23));
    out.push(...R, ...K(32), 0x88, ...K(0x80000000), 0x83, ...R, 0x50, 0xad, ...K(30), 0x86, 0x84);
    const not = [...K(-1), 0x85];
    if (kind < 2) {
      if (konst === 0n) { if (kind === 0) out.push(...K(1 << 29), 0x84); } else {
        out.push(...(kind === 0 ? [...A, ...B, 0x5a] : [...R, ...A, 0x54]), 0xad, ...K(29), 0x86, 0x84);
        if (kind === 0) out.push(...(konst === null ? [...A, ...B, 0x85] : konst >> 63n ? [...A, ...not] : A), ...A, ...R, 0x85, 0x83);
        else out.push(...A, ...R, 0x85, ...(konst === null ? [...B, ...R, 0x85] : konst >> 63n ? [...R, ...not] : R), 0x83);
        out.push(...K(63), 0x88, ...K(28), 0x86, 0x84);
      }
    }
    out.push(...S(NZCV));
    if (rnd(2)) out.push(...R, ...(w ? [...K(32), 0x88] : []), ...sg());
    return out;
  }
  function vec() {
    const v = () => G(VR(rnd(vregs))), sv = () => S(VR(rnd(vregs))), r = rnd(12);
    const bins = [0x0e, 0x23, 0x24, 0x25, 0x2d, 0x37, 0x38, 0x3b, 0x4e, 0x4f, 0x50, 0x51, 0x65, 0x66, 0x6e, 0x6f, 0x70, 0x71, 0x72, 0x73, 0x76, 0x77, 0x78, 0x79, 0x7b, 0x82,
      0x85, 0x86, 0x8e, 0x8f, 0x90, 0x91, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9b, 0x9c, 0x9d, 0x9e, 0x9f, 0xae, 0xb1, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xbc, 0xbf, 0xce, 0xd1, 0xd5, 0xd6, 0xd8, 0xdc, 0xdf];
    const uns = [0x4d, 0x60, 0x61, 0x62, 0x7c, 0x7d, 0x7e, 0x7f, 0x80, 0x81, 0x87, 0x88, 0x89, 0x8a, 0xa0, 0xa1, 0xa7, 0xa8, 0xa9, 0xaa, 0xc0, 0xc1, 0xc7, 0xc8, 0xc9, 0xca, 0xe0, 0xe1, 0xec, 0xed];
    if (r < 4) return [...v(), ...v(), ...V(pick(bins)), ...sv()];
    if (r < 5) return [...v(), ...V(pick(uns)), ...sv()];
    if (r < 6) return [...v(), ...k32(rnd(70)), ...V(pick([0x6b, 0x6c, 0x6d, 0x8b, 0x8c, 0x8d, 0xab, 0xac, 0xad, 0xcb, 0xcc, 0xcd])), ...sv()];
    if (r < 7) {
      const s = rnd(4), n = 16 >> s, p = [];
      if (rnd(2)) for (let i = 0; i < 16; i++) p.push(rnd(32));
      else for (let i = 0, f = rnd(32); i < n; i++) { const l = rnd(4) ? (f + i) % (2 * n) : rnd(2 * n); for (let j = 0; j < 1 << s; j++) p.push((l << s) + j); }
      return [...v(), ...v(), ...V(0x0d, ...p), ...sv()];
    }
    if (r < 8) return [...v(), ...v(), ...v(), ...V(0x52), ...sv()];
    if (r < 9) return [...value(1), ...V(0x12), ...K(0), ...V(0x1e, 1), ...sv()];
    if (r < 10) return [...value(1), 0xa7, ...V(pick([0x0f, 0x10, 0x11])), ...sv()];
    if (r < 11) return [...v(), ...word32(1), ...V(0x1c, rnd(4)), ...sv()];
    return [...v(), ...value(1), ...V(0x1e, rnd(2)), ...sv()];
  }
  // As jitcore.zig's tlbCheck; `out`: the label depth of the exit block.
  function access(out) {
    const write = rnd(2), tag = write ? 0x40708 : 0x708, size = pick([1, 2, 4, 8, 16]);
    const b = [...g(), ...(rnd(2) ? [...K(rnd(64) * 8), 0x7c] : []), ...S(6), ...G(1), ...G(6), ...K(8), 0x88, ...K(0x3fff0), 0x83, 0x7c, 0x22, 7, 0xa7, ...L64(tag),
      ...G(6), ...K(size - 1), 0x7c, ...K(12), 0x88, 0x52, 0x04, 0x40, ...K(0x5000 + rnd(64) * 4), ...S(NPC), ...K(rnd(60)), ...S(CODE), 0x0c, ...uleb(out + 1), 0x0b];
    const a = [...G(7), 0xa7, ...L64(tag + 8), ...G(6), 0x7c, 0xa7];
    if (size === 16) return vregs ? [...b, ...a, ...(write ? [...G(VR(rnd(vregs))), ...V(11, 0, 0)] : [...V(0, 0, 0), ...S(VR(rnd(vregs)))])] : [];
    const lo = { 1: [0x30, 0x31], 2: [0x32, 0x33], 4: [0x34, 0x35], 8: [0x29, 0x29] }[size], st = { 1: 0x3c, 2: 0x3d, 4: 0x3e, 8: 0x37 }[size];
    return [...b, ...a, ...(write ? [...g(), st, 0, 0] : [pick(lo), 0, 0, ...sg()])];
  }
  const poll = (out, cost, pc) => [...at(2), 0x28, 2, 0, ...at(1), ...L64(9427968), 0xa7, ...L64(0), ...at(1), ...L64(9427960), 0x52, 0x72, ...G(3), ...K(cost), 0x54, 0x72,
    0x04, 0x40, ...K(pc), ...S(NPC), ...K(66), ...S(CODE), 0x0c, ...uleb(out + 1), 0x0b, ...G(3), ...K(cost), 0x7d, ...S(3)];
  function straight(out, n) {
    const b = [];
    for (let i = 0; i < n; i++) {
      const r = rnd(20);
      if (rnd(24) === 0) { // a delay loop's body: the second tier keeps its steps, and what follows must not fold them
        const x = rnd(regs), step = [...G(XR(x)), ...K(pick([1, 1, 4, -1, 4096])), 0x7c, ...(rnd(2) ? [...K(0xffffffffn), 0x83] : []), ...S(XR(x))];
        for (let k = 12 + rnd(60); k--;) b.push(...step);
        if (rnd(2)) b.push(...G(XR(x)), ...K(1), 0x7c, ...S(XR(x)));
        continue;
      }
      if (r < 8) b.push(...value(1 + rnd(3)), ...sg());
      else if (r < 11) b.push(...setflags());
      else if (r < 14 && vregs) b.push(...vec());
      else if (r < 17) b.push(...access(out));
      else if (r < 18) b.push(...bool(2), 0x04, 0x40, ...value(1), ...sg(), ...(rnd(2) ? [0x05, ...value(2), ...sg()] : []), 0x0b);
      else if (r < 19) b.push(...at(0), ...g(), ...S64(8 * rnd(regs)), ...G(0), ...G(1), ...K(0xd53b0000 + rnd(65536)), ...K(0x7000), ...k32(8351), 0x11, 0, 0, 0x1a);
      else b.push(...bool(1), 0x04, 0x40, ...K(0x6000 + rnd(64) * 4), ...S(NPC), ...K(64), ...S(CODE), 0x0c, ...uleb(out + 1), 0x0b);
    }
    return b;
  }
  body.push(...G(1), 0x50, 0x04, 0x40, ...K(0), 0x0f, 0x0b);
  for (let r = 0; r < regs; r++) body.push(...at(0), ...L64(8 * r), ...S(XR(r)));
  for (let r = 0; r < vregs; r++) body.push(...at(0), ...V(0, 3, ...uleb(288 + 16 * r)), ...S(VR(r)));
  body.push(...at(0), 0x35, 2, ...uleb(264), ...S(NZCV), 0x02, 0x40);
  if (!members) { // a self-loop, or straight code
    const loop = small ? rnd(4) === 0 : rnd(3);
    if (loop) body.push(0x03, 0x40);
    const out = loop ? 1 : 0;
    body.push(...straight(out, small ? 1 + rnd(2) : 2 + rnd(12)));
    if (loop) body.push(...setflags(), ...bool(2), 0x04, 0x40, ...poll(2, 1 + rnd(9), 0x4000), 0x0c, 1, 0x0b);
    body.push(...K(0x6000 + rnd(64) * 4), ...S(NPC), ...K(64), ...S(CODE));
    if (loop) body.push(0x0b);
  } else {
    body.push(...at(1), ...L64(9294208), ...S(9), ...G(9), 0xa7, 0x35, 2, 48, ...K(16), 0x88, ...K(255), 0x83, ...S(11));
    body.push(...K(1), ...G(11), 0x86, ...S(11), ...G(9), 0xa7, 0x35, 2, 48, ...K(15), 0x88, ...K(510), 0x83, ...K(1), 0x84, ...S(8));
    body.push(0x03, 0x40);
    for (let i = 0; i < 2 * members; i++) body.push(0x02, 0x40);
    body.push(...G(8), 0xa7, 0x0e, ...uleb(2 * members));
    for (let i = 0; i <= 2 * members; i++) body.push(...uleb(Math.min(i, 2 * members - 1)));
    for (let m = 0; m < members; m++) {
      const inside = 2 * (members - m) - 1; // blocks still open inside the loop, after this end
      body.push(0x0b, ...poll(inside + 1, 3 + m, 0x4000 + 16 * m));
      body.push(...G(11), ...K(1 << m), 0x83, 0x50, 0x04, 0x40, ...at(1), 0x28, 2, ...uleb(1078024 + 96 * m), ...k32(1000 + m), 0x47, 0x04, 0x40,
        ...K(0x4000 + 16 * m), ...S(NPC), ...K(66), ...S(CODE), 0x0c, ...uleb(inside + 3), 0x0b, ...G(11), ...K(1 << m), 0x84, ...S(11), 0x0b);
      body.push(0x0b, ...straight(inside, 1 + rnd(7)));
      const hop = (t) => t > m ? [0x0c, ...uleb(2 * (t - m - 1))] : [...K(2 * t), ...S(8), 0x0c, ...uleb(inside - 1)];
      const target = rnd(members), deeper = (h, d) => [...h.slice(0, -uleb(1).length), h[h.length - 1] + d];
      if (rnd(3)) body.push(...bool(2), 0x04, 0x40, ...deeper(hop(target), 1), 0x0b);
      if (rnd(4) === 0) body.push(...hop(rnd(members)));
      else if (m === members - 1 || rnd(3) === 0) body.push(...K(0x6000 + rnd(64) * 4), ...S(NPC), ...K(64), ...S(CODE), 0x0c, ...uleb(inside));
    }
    body.push(0x0b);
  }
  body.push(0x0b);
  for (let r = 0; r < regs; r++) body.push(...at(0), ...G(XR(r)), ...S64(8 * r));
  for (let r = 0; r < vregs; r++) body.push(...at(0), ...G(VR(r)), ...V(11, 3, ...uleb(288 + 16 * r)));
  body.push(...at(0), ...G(NZCV), 0x3e, 2, ...uleb(264), ...at(0), ...G(NPC), ...S64(256));
  body.push(...G(CODE), ...K(64), 0x51, 0x04, 0x40, ...G(NPC), ...K(4), 0x83, 0x50, 0x04, 0x40, ...G(0), ...G(1), ...G(2), ...G(3), ...k32(5), 0x13, 0, 0, 0x0b, 0x0b);
  body.push(...G(3), ...K(8), 0x86, ...G(CODE), 0x84);
  return wasm([2, 75, 0x7e, 40, 0x7b], body, true);
}

// ---- run ----
const FNV = 1469598103934665603n, P = 0x100000001b3n;
// The digest, as Wasm: struct x, the data, then the given cells
const digestRange = instance(wasm([1, 1, 0x7e], [0x03, 0x40, ...G(0), ...G(1), 0xa7, ...L64(0), 0x85, ...K(P), 0x7e, ...G(0), ...K(29), 0x88, 0x85, ...S(0),
  ...G(1), ...K(8), 0x7c, 0x22, 1, ...G(2), 0x54, 0x0d, 0, 0x0b, ...G(0)], true), { env: { memory, table } });
const mix = (h, v) => ((((h ^ v) * P) & M64) ^ (h >> 29n)) & M64;

const chunks = [], push = (b) => chunks.push(Buffer.from(b));
const data = new Uint8Array(DATA_BYTES);
for (let i = 0; i < DATA_BYTES; i += 8) new DataView(data.buffer).setBigUint64(i, rnd(3) ? lane() : general(), true);
push(data);
const still = []; // the data TLB: six pages to read, five to write
for (let p = 0; p < 6; p++)
  for (const w of p < 5 ? [0, 0x40000] : [0]) {
    const va = VA + BigInt(p << 12), e = CPU + (Number((va >> 12n) & 16383n) << 4) + w + 0x708;
    still.push([e, va >> 12n], [e + 8, BigInt.asUintN(64, BigInt(DATA) - VA)]);
  }
const put = (addr, size, v) => { const b = Buffer.alloc(16); b.writeUInt32LE(addr, 0); b.writeUInt32LE(size, 4); b.writeBigUInt64LE(v, 8); return b; };
for (const w of [0, 0x40000]) // an empty entry's tag matches no address
  for (let e = 0; e < 16384; e++) view.setBigUint64(CPU + w + 0x708 + 16 * e, M64, true);
push(Buffer.from(new Uint32Array([still.length, 0]).buffer));
for (const [a, v] of still) { push(put(a, 8, v)); view.setBigUint64(a, v, true); }

let modules = [];
if (pack) {
  const fd = openSync(pack, 'r'), size = fstatSync(fd).size, h = Buffer.alloc(16), list = [];
  for (let p = 0; p + 16 <= size;) {
    readSync(fd, h, 0, 16, p);
    const len = h.readUInt32LE(4), words = h.readUInt32LE(8);
    list.push([p + 16, len, h.readUInt32LE(0)]);
    p += 16 + len + 4 * words;
  }
  const from = opt('from'); // --from I: every module from the Ith on, up to --modules
  const chosen = only ? list.filter((m) => m[2] === +only).slice(0, 1) : from !== undefined ? list.slice(+from, +from + nmodules) : Array.from({ length: nmodules }, () => pick(list));
  for (const [p, len, id] of chosen) { const b = Buffer.alloc(len); readSync(fd, b, 0, len, p); modules.push([id, new Uint8Array(b)]); }
  closeSync(fd);
} else
  for (let i = 0; i < nmodules; i++) { const s0 = seed; const m = gen(); if (!only || +only === i) modules.push([i, m, s0]); }

let cases = 0, count = 0, before = new Map();
const codes = new Map();
for (const [id, b] of modules) {
  let f;
  try { f = instance(pack ? forV8(b) : b, { env: { memory, table, ...wide } }); } catch (e) { console.error('module', id, e.message); writeFileSync(join(tmpdir(), 'bad.wasm'), b); process.exit(2); }
  const { puts: own } = state(scan(b)), puts = new Map([...before, ...own]), slot = 9 + (count++ & 1);
  before = own;
  table.set(slot, f);
  const head = Buffer.alloc(16), list = [...puts];
  head.writeUInt32LE(b.length, 0); head.writeUInt32LE(list.length, 4); head.writeUInt32LE(ncases, 8); head.writeUInt32LE(id, 12);
  push(head); push(b); push(Buffer.alloc((8 - b.length % 8) % 8));
  for (const [a, [size, v]] of list) push(put(a, size, v));
  for (let c = 0; c < ncases; c++, cases++) {
    const x = new Uint8Array(X_BYTES), xv = new DataView(x.buffer);
    for (let r = 0; r < 32; r++) xv.setBigUint64(8 * r, general(), true);
    for (let r = 0; r < 64; r++) xv.setBigUint64(288 + 8 * r, lane(), true);
    xv.setUint32(264, rnd(16) * 2 ** 28, true);
    xv.setUint32(268, rnd(12) ? 0 : pick([1 << 22, 1 << 23, 3 << 22, 1 << 24, 1 << 25]), true);
    xv.setUint32(272, pick([0, 16, 16, 16, 1, 4, 0x8000010]), true);
    const irq = BigInt(rnd(40) ? WORD : WORD + 16), jl = BigInt(rnd(8) ? 200 + rnd(3000) : rnd(40));
    // the member that run() entered is in the cell of puts that names it
    bytes.set(x, X); bytes.set(data, DATA);
    view.setUint32(WORD + 16, 1, true);
    for (const [a, [size, v]] of list) size === 8 ? view.setBigUint64(a, v, true) : view.setUint32(a, Number(v), true);
    const ret = BigInt.asUintN(64, f(BigInt(X), BigInt(CPU), irq, jl));
    codes.set(Number(ret & 255n), (codes.get(Number(ret & 255n)) ?? 0) + 1);
    let h = digestRange(BigInt.asIntN(64, FNV), BigInt(X), BigInt(X + X_BYTES), 0n);
    h = BigInt.asUintN(64, digestRange(h, BigInt(DATA), BigInt(DATA + DATA_BYTES), 0n));
    for (const [a, [size]] of list) h = mix(h, size === 8 ? view.getBigUint64(a, true) : BigInt(view.getUint32(a, true)));
    const t = Buffer.alloc(32);
    [irq, jl, ret, h].forEach((v, i) => t.writeBigUInt64LE(v, 8 * i));
    push(x); push(t);
  }
}
const file = opt('keep', join(tmpdir(), `kwemu_diff.${process.pid}`));
writeFileSync(file, Buffer.concat(chunks));
if (argv.includes('--codes')) console.log([...codes].sort((a, b) => b[1] - a[1]).slice(0, 12).map(([c, n]) => `${c}:${n}`).join(' '));
const r = spawnSync(process.env.KWEMU_DIFF ?? 'out/kwemu_diff', only || argv.includes('--verbose') ? [file, 'v'] : [file], { stdio: 'inherit' });
if (!opt('keep')) unlinkSync(file);
process.exit(r.status ?? 3);
