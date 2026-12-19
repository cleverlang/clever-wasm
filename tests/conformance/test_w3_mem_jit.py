#!/usr/bin/env python3
"""Native JIT conformance for Wasm 3.0 multi-memory, memory64, custom 1-byte pages and threads
atomics (track W3-3: src/jit_w3_mem.clvr, src/jit_w3_mem_x86_64.clvr).

Every call runs on two fresh instances through `out/jit_test --batch --require-native` (ARM64; pass
`--jit-test out/jit_test_x86_64` on x86_64), which demands bit-exact agreement of the status,
results, every memory's bytes and page count, and globals between the verified interpreter and
native code, and that the called function is native. Each call also carries the exact status an
independent Python model of the spec predicts (0, TRAP_MEM_OOB 4, TRAP_UNALIGNED_ATOMIC 14,
TRAP_WAIT_UNSHARED 16, TRAP_WAIT_DEADLOCK 17), so a bug shared by both engines still fails.

  memories  four memories (i32 / i64 addresses, 64 KiB / 1-byte pages): every load / store width,
            offsets up to 2^64 - 16, boundary and wrapping addresses, memory.size / grow
            (then access the grown range), memory.copy between every pair of memories,
            memory.fill, memory.init / data.drop
  pages     a single memory of 1-byte pages (now in the extended layout, so native)
  atomics   every 0xFE access op x {shared i32 memory 0, shared i64 memory 1 (offsets up to
            2^32 + 8, which splits cmpxchg / wait into IR_MX_EA + access), unshared memory 2}:
            aligned, last slot, misaligned, out of bounds, wrapping; wait / notify / fence;
            RMW and cmpxchg under register pressure (ARM64 LL/SC scratch saves)

On ARM64 the whole suite runs twice: with the host's FEAT_LSE atomics and with CW_JIT_NO_LSE=1
(ARMv8.0 LDAXR / STLXR loops).

  python3 tests/conformance/test_w3_mem_jit.py [--jit-test PATH] [--json OUT] [--no-llsc]
Exit status 0 iff every call agrees, runs natively and has the predicted status.
"""
import argparse
import json
import os
import platform
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "../.."))
sys.path.insert(0, HERE)
import run_jit_diff  # noqa: E402

M32 = (1 << 32) - 1
M64 = (1 << 64) - 1
OOB, UNALIGNED, UNSHARED, DEADLOCK = 4, 14, 16, 17
WASM_TOOLS = os.environ.get("WASM_TOOLS") or shutil.which("wasm-tools") or os.path.join(REPO, "out/tools/wasm-tools")


def wat_to_wasm(wat, td, name):
    src = os.path.join(td, f"{name}.wat")
    out = os.path.join(td, f"{name}.wasm")
    with open(src, "w") as f:
        f.write(wat)
    r = subprocess.run([WASM_TOOLS, "parse", src, "-o", out], capture_output=True, text=True)
    if r.returncode:
        raise RuntimeError(f"wasm-tools parse failed on {name}: {r.stderr}")
    return out


# ---- memories -----------------------------------------------------------------------------------

# (name, address type, initial pages, max pages, log2 page size)
MEMS = [("m0", "i32", 1, 4, 16), ("m1", "i64", 1, 4, 16), ("m2", "i32", 70000, 200000, 0), ("m3", "i64", 3, 40, 0)]
LOADS = [("i32.load", "i32", 4), ("i64.load", "i64", 8), ("i32.load8_s", "i32", 1), ("i32.load16_u", "i32", 2),
         ("i64.load32_s", "i64", 4), ("i64.load8_u", "i64", 1), ("i64.load16_s", "i64", 2),
         ("f32.load", "f32", 4), ("f64.load", "f64", 8)]
STORES = [("i32.store", "i32", 4), ("i64.store", "i64", 8), ("i32.store8", "i32", 1), ("i64.store16", "i64", 2),
          ("i64.store32", "i64", 4), ("f32.store", "f32", 4), ("f64.store", "f64", 8)]
STORE_VALS = {"i32": 0x89ABCDEF, "i64": 0x0123456789ABCDEF, "f32": 0x40490FDB, "f64": 0x400921FB54442D18}


def cur_bytes(mem):
    return mem[2] << mem[4]


def offsets(mem):
    if mem[1] == "i32":
        return [0, 3, 0xFFF0]
    return [0, 3, 0xFFF0, 1 << 32, M64 - 15]


def addrs(mem, w, off):
    cur = cur_bytes(mem)
    xs = {0, 1, 7, max(cur - w - off, 0), max(cur - w - off + 1, 0), max(cur - off, 0), cur, 1 << 31, M32}
    if mem[1] == "i64":
        xs |= {1 << 32, 1 << 63, M64, (M64 - off + 1 + 0x10) & M64, M64 - w + 1}
    return sorted(x & (M32 if mem[1] == "i32" else M64) for x in xs)


def access_status(mem, addr, off, w):
    return 0 if addr + off + w <= cur_bytes(mem) else OOB


def memories_module():
    lines = []
    for name, at, lo, hi, lg in MEMS:
        page = " (pagesize 1)" if lg == 0 else ""
        lines.append(f"(memory ${name} {at} {lo} {hi}{page})")
    for k, (name, at, lo, hi, lg) in enumerate(MEMS):
        c = "i64.const" if at == "i64" else "i32.const"
        cur = lo << lg
        head = "".join(f"\\{b:02x}" for b in (1, 2, 3, 4, 5, 6, 7, 8, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8)[:min(16, cur)])
        lines.append(f'(data (memory ${name}) ({c} 0) "{head}")')
        if cur >= 32:
            lines.append(f'(data (memory ${name}) ({c} {cur - 16}) "\\a1\\a2\\a3\\a4\\a5\\a6\\a7\\a8\\b9\\ba\\bb\\bc\\bd\\be\\bf\\c0")')
    lines.append('(data $p "0123456789abcdefghijklmnopqrstuv")')
    calls = []
    for k, mem in enumerate(MEMS):
        name, at = mem[0], mem[1]
        for oi, off in enumerate(offsets(mem)):
            for op, t, w in LOADS:
                ex = f"ld_{name}_{op.replace('.', '_')}_{oi}"
                lines.append(f'(func (export "{ex}") (param {at}) (result {t}) ({op} ${name} offset={off} (local.get 0)))')
                calls += [(ex, [a], access_status(mem, a, off, w)) for a in addrs(mem, w, off)]
            for op, t, w in STORES:
                ex = f"st_{name}_{op.replace('.', '_')}_{oi}"
                lines.append(f'(func (export "{ex}") (param {at} {t}) ({op} ${name} offset={off} (local.get 0) (local.get 1)))')
                calls += [(ex, [a, STORE_VALS[t]], access_status(mem, a, off, w)) for a in addrs(mem, w, off)]
        lines.append(f'(func (export "size_{name}") (result {at}) (memory.size ${name}))')
        lines.append(f'(func (export "grow_{name}") (param {at}) (result {at}) (memory.grow ${name} (local.get 0)))')
        # Grow, then store at the last byte of the grown memory and read it back (stale bounds fail).
        lines.append(f'(func (export "growuse_{name}") (param {at}) (result i32) (local {at}) '
                     f'(local.set 1 (memory.grow ${name} (local.get 0))) '
                     f'(i32.store8 ${name} (i{at[1:]}.sub (i{at[1:]}.mul (memory.size ${name}) ({at}.const {1 << mem[4]})) ({at}.const 1)) (i32.const 0x5a)) '
                     f'(i32.load8_u ${name} (i{at[1:]}.sub (i{at[1:]}.mul (memory.size ${name}) ({at}.const {1 << mem[4]})) ({at}.const 1))))')
        calls.append((f"size_{name}", [], 0))
        for d in (0, 1, mem[3] - mem[2], mem[3] - mem[2] + 1, M32 if at == "i32" else M64):
            calls.append((f"grow_{name}", [d], 0))
        for d in (0, 1, mem[3] - mem[2]):
            calls.append((f"growuse_{name}", [d], 0))
        # memory.fill / memory.init
        lines.append(f'(func (export "fill_{name}") (param {at} i32 {at}) (memory.fill ${name} (local.get 0) (local.get 1) (local.get 2)))')
        lines.append(f'(func (export "init_{name}") (param {at} i32 i32) (memory.init ${name} $p (local.get 0) (local.get 1) (local.get 2)))')
        lines.append(f'(func (export "dropinit_{name}") (param {at}) (data.drop $p) (memory.init ${name} $p (local.get 0) (i32.const 0) (i32.const 1)))')
        cur = cur_bytes(mem)
        top = M32 if at == "i32" else M64
        for d, n in ((0, 16), (cur - 16, 16), (cur - 15, 16), (cur, 0), (cur + 1, 0), (top, 1), (top, 0), (5, cur - 5), (5, cur - 4)):
            d, n = d & top, n & top
            calls.append((f"fill_{name}", [d, 0xA5, n], 0 if d + n <= cur else OOB))
        for d, s, n in ((0, 0, 32), (cur - 32, 0, 32), (cur - 31, 0, 32), (0, 1, 32), (cur, 32, 0), (cur + 1, 0, 0), (top, 0, 1), (7, 3, 9)):
            d, s, n = d & top, s & M32, n & M32
            calls.append((f"init_{name}", [d, s, n], 0 if d + n <= cur and s + n <= 32 else OOB))
        calls.append((f"dropinit_{name}", [0], OOB))
        calls.append((f"dropinit_{name}", [cur], OOB))
    # Every call runs on a freshly reset instance: bytes stored by earlier calls into any memory's
    # slot must read back as zero (the loader zeroes each memory's initial pages, memory.grow the
    # new ones, and cw_jit_reset each memory's live range).
    probe = " ".join(f"(i64.load ${m[0]} ({'i64' if m[1] == 'i64' else 'i32'}.const 100)) (i64.or)" for m in MEMS[:3])
    lines.append(f'(func (export "probe") (result i64) (i64.const 0) {probe} '
                 f'(i64.load8_u $m3 (i64.const 2)) (i64.or))')
    for m in MEMS[:3]:
        calls.append((f"st_{m[0]}_i64_store_0", [100, M64], 0))
        calls.append((f"growuse_{m[0]}", [1], 0))
    calls.append(("st_m3_i32_store8_0", [2, 0xFF], 0))
    calls.append(("probe", [], (0, "3")))  # m3's byte 2 comes from its data segment (\03)
    # memory.copy between every pair of memories (n has the narrower address type)
    for di, dm in enumerate(MEMS):
        for si, sm in enumerate(MEMS):
            nt = "i64" if dm[1] == "i64" and sm[1] == "i64" else "i32"
            ex = f"copy_{dm[0]}_{sm[0]}"
            lines.append(f'(func (export "{ex}") (param {dm[1]} {sm[1]} {nt}) (memory.copy ${dm[0]} ${sm[0]} (local.get 0) (local.get 1) (local.get 2)))')
            dc, sc = cur_bytes(dm), cur_bytes(sm)
            dtop, stop = (M32 if dm[1] == "i32" else M64), (M32 if sm[1] == "i32" else M64)
            ntop = M32 if nt == "i32" else M64
            for d, s, n in ((0, 0, 16), (3, 0, 13), (0, 3, 13), (dc - 16, sc - 16, 16), (dc - 15, 0, 16), (0, sc - 15, 16),
                            (dc, sc, 0), (dc + 1, 0, 0), (0, sc + 1, 0), (dtop, 0, 1), (0, stop, 1), (1, 0, ntop), (0, 0, min(dc, sc))):
                d, s, n = d & dtop, s & stop, n & ntop
                calls.append((ex, [d, s, n], 0 if d + n <= dc and s + n <= sc else OOB))
    return "(module\n  " + "\n  ".join(lines) + ")", calls


def pages_module():
    wat = """(module (memory 3 10 (pagesize 1))
      (data (i32.const 0) "\\11\\22\\33")
      (func (export "ld") (param i32) (result i32) (i32.load8_u (local.get 0)))
      (func (export "ld16") (param i32) (result i32) (i32.load16_u offset=1 (local.get 0)))
      (func (export "st") (param i32 i32) (i32.store8 (local.get 0) (local.get 1)))
      (func (export "size") (result i32) (memory.size))
      (func (export "growld") (param i32 i32) (result i32) (drop (memory.grow (local.get 0))) (i32.load8_u (local.get 1)))
      (func (export "fill") (param i32 i32 i32) (memory.fill (local.get 0) (local.get 1) (local.get 2)))
      (func (export "copy") (param i32 i32 i32) (memory.copy (local.get 0) (local.get 1) (local.get 2))))"""
    calls = [("ld", [a], 0 if a < 3 else OOB) for a in (0, 2, 3, 4, M32)]
    calls += [("ld16", [a], 0 if a + 3 <= 3 else OOB) for a in (0, 1, 2)]
    calls += [("st", [a, 0x7f], 0 if a < 3 else OOB) for a in (0, 2, 3)]
    calls += [("size", [], 0)]
    calls += [("growld", [d, a], 0 if a < 3 + (d if 3 + d <= 10 else 0) else OOB) for d, a in ((1, 3), (1, 4), (7, 9), (7, 10), (8, 3))]
    calls += [("fill", [d, 9, n], 0 if d + n <= 3 else OOB) for d, n in ((0, 3), (1, 3), (3, 0), (4, 0))]
    calls += [("copy", [d, s, n], 0 if d + n <= 3 and s + n <= 3 else OOB) for d, s, n in ((1, 0, 2), (0, 1, 2), (0, 1, 3))]
    return wat, calls


# ---- atomics ------------------------------------------------------------------------------------

SLOTS = [("i32", 2, ""), ("i64", 3, ""), ("i32", 0, "8"), ("i32", 1, "16"), ("i64", 0, "8"), ("i64", 1, "16"), ("i64", 2, "32")]
RMW = ["add", "sub", "and", "or", "xor", "xchg"]
# (name, address type, pages, shared)
AMEMS = [("s0", "i32", 1, True), ("s1", "i64", 1, True), ("u2", "i32", 1, False)]


def atomic_ops():
    ops = []
    for k, (t, lw, sfx) in enumerate(SLOTS):
        ops.append((f"load{k}", f"{t}.atomic.load{sfx}" + ("_u" if sfx else ""), "load", t, lw))
        ops.append((f"store{k}", f"{t}.atomic.store{sfx}", "store", t, lw))
        for g in RMW + ["cmpxchg"]:
            ops.append((f"{g}{k}", f"{t}.atomic.rmw{sfx}.{g}" + ("_u" if sfx else ""), g, t, lw))
    return ops


def atomics_module():
    lines = [f"(memory ${n} {at} {p} {p} {'shared' if sh else ''})" for n, at, p, sh in AMEMS]
    for n, at, p, sh in AMEMS:
        c = "i64.const" if at == "i64" else "i32.const"
        lines.append(f'(data (memory ${n}) ({c} 64) "\\ef\\cd\\ab\\89\\67\\45\\23\\01\\10\\32\\54\\76\\98\\ba\\dc\\fe")')
    calls = []
    for n, at, p, sh in AMEMS:
        cur = p << 16
        top = M32 if at == "i32" else M64
        offs = [0, 8] + ([(1 << 32) + 8] if at == "i64" else [])
        for oi, off in enumerate(offs):
            o = f" offset={off}" if off else ""

            def status(addr, lw, unshared_wait=False):
                ea = addr + off
                w = 1 << lw
                if (ea & M64) % w:
                    return UNALIGNED
                if ea + w > cur:
                    return OOB
                return UNSHARED if unshared_wait else 0

            for ex, op, g, t, lw in atomic_ops():
                f = f"a_{n}_{ex}_{oi}"
                if g == "load":
                    lines.append(f'(func (export "{f}") (param {at}) (result {t}) ({op} ${n}{o} (local.get 0)))')
                    tail = []
                elif g == "store":
                    lines.append(f'(func (export "{f}") (param {at} {t}) ({op} ${n}{o} (local.get 0) (local.get 1)))')
                    tail = [0xF0E1D2C3B4A59687 & (M32 if t == "i32" else M64)]
                elif g == "cmpxchg":
                    lines.append(f'(func (export "{f}") (param {at} {t} {t}) (result {t}) ({op} ${n}{o} (local.get 0) (local.get 1) (local.get 2)))')
                    tail = None
                else:
                    lines.append(f'(func (export "{f}") (param {at} {t}) (result {t}) ({op} ${n}{o} (local.get 0) (local.get 1)))')
                    tail = [0x8000000180000001 & (M32 if t == "i32" else M64)]
                w = 1 << lw
                base = 64 - off if off <= 64 else None
                addr_list = [a for a in (base, (base + 8) if base is not None else None, cur - w - off, cur - off - w + 1,
                                         cur - off, (top - w + 1) & top, (1 << 40) if at == "i64" else None,
                                         (M64 + 1 - off + 64) if at == "i64" and off else None) if a is not None and a >= 0]
                for a in addr_list:
                    a &= top
                    if tail is None:
                        tm = M32 if t == "i32" else M64
                        # expected matches the data at 64 when aligned there (cmpxchg succeeds), else fails
                        for e, r in ((0x0123456789ABCDEF & tm, 0x5555555555555555 & tm), (0xEF & tm, 0xAAAA & tm),
                                     (0xFFFFFFFFFFFFFFEF & tm, 7), (0, 0)):
                            calls.append((f, [a, e, r], status(a, lw)))
                    else:
                        calls.append((f, [a] + tail, status(a, lw)))
            # wait / notify
            lines.append(f'(func (export "notify_{n}_{oi}") (param {at} i32) (result i32) (memory.atomic.notify ${n}{o} (local.get 0) (local.get 1)))')
            lines.append(f'(func (export "wait32_{n}_{oi}") (param {at} i32 i64) (result i32) (memory.atomic.wait32 ${n}{o} (local.get 0) (local.get 1) (local.get 2)))')
            lines.append(f'(func (export "wait64_{n}_{oi}") (param {at} i64 i64) (result i32) (memory.atomic.wait64 ${n}{o} (local.get 0) (local.get 1) (local.get 2)))')
            wrap = [(M64 + 1 - off + 64)] if at == "i64" and off else []
            for a in ([64 - off] if off <= 64 else []) + wrap + [0, (cur - off - 4) if cur >= off + 4 else 0, cur - off + 4 if cur >= off else 0, 66 - off if off <= 66 else 1]:
                a &= top
                calls.append((f"notify_{n}_{oi}", [a, 1], status(a, 2)))
                ea = a + off
                for lw, f, data in ((2, f"wait32_{n}_{oi}", 0x89ABCDEF), (3, f"wait64_{n}_{oi}", 0x0123456789ABCDEF)):
                    st = status(a, lw, unshared_wait=not sh)
                    loaded = data if ea == 64 else 0
                    for e, timeout in ((loaded, 0), (loaded, 1000), (loaded ^ 1, 0), (loaded ^ 1, M64), (loaded, M64)):
                        if st:
                            want = st
                        else:
                            want = 0 if e != loaded or timeout >> 63 == 0 else DEADLOCK
                        calls.append((f, [a, e & (M32 if lw == 2 else M64), timeout], want))
    lines.append('(func (export "fence") (result i32) (atomic.fence) (i32.const 1))')
    calls.append(("fence", [], 0))
    # Register pressure: 14 live values across LL/SC loops (ARM64 saves its scratch registers).
    body = " ".join(f"(local.set {k + 1} (i64.mul (local.get 0) (i64.const {2 * k + 3})))" for k in range(14))
    keep = " ".join(f"(local.get {k + 1}) (i64.add)" for k in range(14))
    for g in ("add", "and", "xor", "xchg", "cmpxchg"):
        args = "(i32.const 64) (local.get 0) (local.get 3)" if g == "cmpxchg" else "(i32.const 64) (local.get 0)"
        lines.append(f'(func (export "press_{g}") (param i64) (result i64) (local {"i64 " * 14}) {body} '
                     f'(i64.atomic.rmw.{g} $s0 {args}) {keep} '
                     f'(i64.atomic.rmw16.{g}_u $s0 offset=2 {args}) (i64.add) '
                     f'(i64.atomic.rmw8.{g}_u $s1 (i64.const 65) {"(local.get 0) (local.get 5)" if g == "cmpxchg" else "(local.get 0)"}) (i64.add))')
        for v in (0, 1, 0x0123456789ABCDEF, M64):
            calls.append((f"press_{g}", [v], 0))
    return "(module\n  " + "\n  ".join(lines) + ")", calls


def run(jit_test, td, name, wat, calls, env_label, tally):
    wasm = wat_to_wasm(wat, td, name)
    batch = [(e, a, x[0] if isinstance(x, tuple) else x) for e, a, x in calls]
    res = []
    for k in range(0, len(batch), 4000):
        res += run_jit_diff.run_batch(jit_test, wasm, batch[k:k + 4000], True)
    group = tally.setdefault(f"{name}{env_label}", {"calls": 0, "agree": 0, "native": 0, "status": {}})
    for (e, a, x, ok, kv, line), (_, _, want) in zip(res, calls):
        native = kv.get("native") == "1"
        good = ok and native and kv.get("match") == "1"
        if isinstance(want, tuple):
            good = good and kv.get("res") == want[1]
        group["calls"] += 1
        group["agree"] += good
        group["native"] += native
        st = kv.get("status", "?")
        group["status"][st] = group["status"].get(st, 0) + 1
        if not good:
            tally.setdefault("_failures", []).append(f"{name}{env_label}: {e}{a} expect={x}: {line}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--jit-test", default=os.path.join(REPO, "out", "jit_test"))
    ap.add_argument("--json", default="")
    ap.add_argument("--no-llsc", action="store_true", help="ARM64: skip the CW_JIT_NO_LSE=1 pass")
    args = ap.parse_args()
    modes = [("", None)]
    if platform.machine() in ("arm64", "aarch64") and not args.no_llsc:
        modes.append(("+llsc", "1"))
    tally = {}
    with tempfile.TemporaryDirectory() as td:
        suites = [("memories",) + memories_module(), ("pages",) + pages_module(), ("atomics",) + atomics_module()]
        for label, val in modes:
            if val is None:
                os.environ.pop("CW_JIT_NO_LSE", None)
            else:
                os.environ["CW_JIT_NO_LSE"] = val
            for name, wat, calls in suites:
                run(args.jit_test, td, name, wat, calls, label, tally)
        os.environ.pop("CW_JIT_NO_LSE", None)
    failures = tally.pop("_failures", [])
    print("=== W3-3 native multi-memory / memory64 / atomics: JIT == interpreter == model, native ===")
    total = agree = 0
    for name, g in tally.items():
        st = " ".join(f"{k}:{v}" for k, v in sorted(g["status"].items()))
        print(f"  {name:16s} calls={g['calls']:6d} agree={g['agree']:6d} native={g['native']:6d}  status[{st}]")
        total += g["calls"]
        agree += g["agree"]
    print(f"  TOTAL            calls={total} agree={agree} failures={len(failures)}")
    for f in failures[:40]:
        print("  FAIL " + f)
    if args.json:
        with open(args.json, "w") as f:
            json.dump({"total": total, "agree": agree, "groups": tally, "failures": failures}, f, indent=1)
    return 0 if total and agree == total and not failures else 1


if __name__ == "__main__":
    sys.exit(main())
