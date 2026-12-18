import fs from 'node:fs';
import assert from 'node:assert/strict';

const artifact = process.argv[2] ?? new URL('../../dist/clever_wasm.wasm', import.meta.url);
const bytes = fs.readFileSync(artifact);
const mod = new WebAssembly.Module(bytes);
assert.deepEqual(WebAssembly.Module.imports(mod), []);
const required = ['clever_wasm_load','clever_wasm_find_export','clever_wasm_call','clever_wasm_fuel_remaining','clever_wasm_resume_host'];
for (const name of required) assert.ok(WebAssembly.Module.exports(mod).some(x => x.name === name), `missing ${name}`);
const {exports:e} = new WebAssembly.Instance(mod, {});
assert.ok(e.memory instanceof WebAssembly.Memory);
const heap = Number(e.__heap_base.value);
const grow = Math.ceil((heap + 10*1024*1024 - e.memory.buffer.byteLength)/65536);
if (grow > 0) e.memory.grow(grow);
let p = (heap + 63) & ~63;
function alloc(n) { const r=p; p=(p+n+7)&~7; return r; }
function put(data) { const at=alloc(data.length); new Uint8Array(e.memory.buffer,at,data.length).set(data); return at; }
function uleb(n) { const out=[]; do { let b=n&127; n>>>=7; if(n) b|=128; out.push(b); } while(n); return out; }
function str(s) { const a=[...Buffer.from(s)]; return [...uleb(a.length),...a]; }
function section(id, payload) { return [id,...uleb(payload.length),...payload]; }
function wasm(sections) { return Uint8Array.from([0,97,115,109,1,0,0,0,...sections.flat()]); }
function guest(imported, directImport=false) {
  const types=section(1,[1,0x60,0,1,0x7f]);
  const imports=imported ? section(2,[1,...str('env'),...str('answer'),0,0]) : [];
  const funcs=imported && directImport ? [] : section(3,[1,0]);
  const exports=section(7,[1,...str('run'),0,imported && !directImport ? 1 : 0]);
  const sections=[types,imports,funcs,exports];
  if (!(imported && directImport)) {
    const body=imported ? [0,0x10,0,0x41,7,0x6a,0x0b] : [0,0x41,42,0x0b];
    sections.push(section(10,[1,...uleb(body.length),...body]));
  }
  return wasm(sections);
}
if (process.env.HOST_GUEST_OUT) fs.writeFileSync(process.env.HOST_GUEST_OUT, guest(true));
if (process.env.HOST_GUEST_DIRECT_OUT) fs.writeFileSync(process.env.HOST_GUEST_DIRECT_OUT, guest(true,true));
function fresh() { p=(heap+63)&~63; }
function runGuest(g, expectedImport=false, directImport=false) {
  fresh();
  const gptr=put(g), vmWords=1<<20, vm=alloc(vmWords*8), mem=alloc(65536), out=alloc(64);
  new Uint8Array(e.memory.buffer,vm,vmWords*8).fill(0);
  new Uint8Array(e.memory.buffer,mem,65536).fill(0);
  new BigUint64Array(e.memory.buffer,out,8).fill(0n);
  assert.equal(e.clever_wasm_load(gptr,BigInt(g.length),vm,BigInt(vmWords),mem,65536n)>>>0,0);
  const name=put(Buffer.from('run'));
  const fn=e.clever_wasm_find_export(gptr,BigInt(g.length),vm,BigInt(vmWords),name,3n)>>>0;
  const fuel=1_000n;
  const status=e.clever_wasm_call(vm,BigInt(vmWords),mem,65536n,fn,0,0n,0,fuel,out,8n)>>>0;
  if (!expectedImport) {
    assert.equal(status,0); assert.equal(new BigUint64Array(e.memory.buffer,out,8)[0],42n); return;
  }
  assert.equal(status,24,'the pure interpreter reports ERR_UNSUPPORTED_RUNTIME while retaining the pending host call');
  const before=e.clever_wasm_fuel_remaining(vm,BigInt(vmWords));
  if (directImport) assert.equal(before,fuel,'a directly exported import has no guest instruction to charge');
  else assert.ok(before>0n && before<fuel,'fuel is charged up to the suspension point');
  const view=new BigUint64Array(e.memory.buffer);
  const hostResultSlot=84000+Number(view[vm/8+17]); // OFF_VSTACK + HDR_HOST_BASE, matching jit/jit_host_imports.h
  view[vm/8+hostResultSlot]=40n;
  assert.equal(e.clever_wasm_resume_host(vm,BigInt(vmWords),mem,65536n,out,8n)>>>0,0);
  assert.equal(new BigUint64Array(e.memory.buffer,out,8)[0],directImport?40n:47n,directImport?'directly exported import returns host result':'guest resumes with host result 40 and adds 7');
  const after=e.clever_wasm_fuel_remaining(vm,BigInt(vmWords));
  if (directImport) assert.equal(after,before-1n,'direct import return consumes one interpreter step');
  else assert.ok(after<before,'resume continues with the remaining fuel');
  console.log(`${directImport?'direct import':'nested import'} callback: result=${new BigUint64Array(e.memory.buffer,out,8)[0]}, fuel=${fuel}->${before}->${after}`);
}
runGuest(guest(false));
if (!process.argv.includes("--plain-only")) { runGuest(guest(true),true); runGuest(guest(true,true),true,true); }
console.log(`standalone host-call test passed: ${bytes.length} bytes`);
