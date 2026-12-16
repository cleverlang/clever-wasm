#!/usr/bin/env python3
"""libsodium test suite: native C vs cleverWASM (AOT-to-C and JIT) vs V8 vs Wasmtime.

Every test of libsodium's test/default is built twice from one source tree with one Zig toolchain:
  * benchmark build (-DBENCHMARKS): times `xmain()` from inside the program. libsodium turns printf
    into a no-op in this build, so it checks return codes but NOT the computed bytes;
  * verification build (-DBROWSER_TESTS): prints every computed value, which `verify` compares byte
    for byte with libsodium's own test/default/<name>.exp, on every engine.

  bench_libsodium_96.py build   --work W --libsodium SRC --zig ZIG [--wasm-from W2]
  bench_libsodium_96.py aot     --work W --emit EMIT [--cc clang]
  bench_libsodium_96.py verify  --work W --cw-jit CLI --node NODE --wasmtime WT
  bench_libsodium_96.py bench   --work W --cw-jit CLI --node NODE --wasmtime WT [--trials 5] [--pin CPU] [--add]
  bench_libsodium_96.py startup --work W --cw-jit CLI --node NODE --wasmtime WT [--trials 30] [--pin CPU]
  bench_libsodium_96.py report  --work W

EMIT is tests/conformance/w3_aot_emit.c linked with the generated C of src/api.clvr; CLI is
out/clever-wasm (tools/build_cli.sh). docs/LIBSODIUM.md lists the complete commands.

Two Wasm feature sets: `lime1` (the portable baseline, used for the main table) and `wide`
(lime1 + simd128 + wide-arithmetic; engines without wide-arithmetic are skipped).
"""
import argparse
import concurrent.futures
import glob
import json
import math
import os
import platform
import re
import shutil
import statistics
import subprocess
import sys
import time

FEATURES = {"lime1": "lime1", "wide": "lime1+simd128+wide_arithmetic"}
TIERS = [5000, 100, 3]  # iterations per run, chosen per test from its native time
AOT_MODES = {
    "aot": ["-DCW_AOT_GUARD_MEM"],
    "aot-relaxed": ["-DCW_AOT_GUARD_MEM", "-DCW_AOT_RELAXED_TRAPS"],
    "aot-checked": [],
}
LABEL = {"native": "Native C", "native-noslp": "Native C, no SLP", "aot": "AOT-C", "aot-relaxed": "AOT-C relaxed traps", "aot-checked": "AOT-C checked",
         "jit": "cleverWASM JIT", "node": "V8", "wasmtime": "Wasmtime"}

# WASI Preview 1 host for the emitted C: the seven functions libsodium's tests import.
WASI_HOST = r"""
#include MODC
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <sys/random.h>
#define H(n) uint64_t cw_import_wasi_snapshot_preview1_##n
#define CTX cw_ctx_t *c, uint8_t *m
static int exit_code;
static int in(cw_ctx_t *c, uint64_t p, uint64_t n) { uint64_t l = cw_len(c); return n <= l && p <= l - n; }
H(clock_time_get)(CTX, uint64_t id, uint64_t pr, uint64_t o) {
  struct timespec t; (void)pr;
  if (!in(c, o, 8)) return 21;
  clock_gettime(id ? CLOCK_MONOTONIC : CLOCK_REALTIME, &t);
  uint64_t n = (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
  memcpy(m + o, &n, 8); return 0;
}
H(fd_close)(CTX, uint64_t f) { (void)c; (void)m; (void)f; return 0; }
H(fd_seek)(CTX, uint64_t f, uint64_t o, uint64_t w, uint64_t r) { (void)c; (void)m; (void)f; (void)o; (void)w; (void)r; return 70; }
H(fd_fdstat_get)(CTX, uint64_t f, uint64_t o) {
  if (f > 2) return 8;
  if (!in(c, o, 24)) return 21;
  memset(m + o, 0, 24); m[o] = 4; return 0;  /* a regular file: buffered, as in the other engines */
}
H(fd_write)(CTX, uint64_t f, uint64_t v, uint64_t n, uint64_t o) {
  uint32_t total = 0;
  if (f != 1 && f != 2) return 8;
  if (!in(c, v, n * 8) || !in(c, o, 4)) return 21;
  for (uint64_t i = 0; i < n; i++) {
    uint32_t p, l; memcpy(&p, m + v + 8 * i, 4); memcpy(&l, m + v + 8 * i + 4, 4);
    if (!in(c, p, l)) return 21;
    fwrite(m + p, 1, l, f == 1 ? stdout : stderr); total += l;
  }
  memcpy(m + o, &total, 4); return 0;
}
H(random_get)(CTX, uint64_t p, uint64_t n) {
  if (!in(c, p, n)) return 21;
  while (n) { size_t k = n > 256 ? 256 : (size_t)n; if (getentropy(m + p, k)) return 29; p += k; n -= k; }
  return 0;
}
H(proc_exit)(CTX, uint64_t x) { (void)m; exit_code = (int)x; c->trap = 99; return 0; }
int main(void) {
  static cw_ctx_t c;
#ifndef CW_AOT_GUARD_MEM
  c.mem_len = 1ull << 30; c.mem = calloc(c.mem_len, 1);
#endif
  cw_init(&c);
  if (!c.trap) cw_exp__start(&c);
  fflush(stdout);
  if (c.trap && c.trap != 99) { fprintf(stderr, "wasm trap %u\n", c.trap); return 134; }
  return exit_code;
}
"""

NODE_HOST = r"""
import { readFileSync } from "node:fs";
import { WASI } from "node:wasi";
const wasi = new WASI({ version: "preview1", args: ["t"], env: {}, returnOnExit: true });
const bytes = readFileSync(process.argv[2]);
const t0 = process.hrtime.bigint();
const mod = new WebAssembly.Module(bytes);
const t1 = process.hrtime.bigint();
if (process.argv[3] === "--compile") { console.log(String(t1 - t0)); process.exit(0); }
process.exitCode = wasi.start(new WebAssembly.Instance(mod, wasi.getImportObject()));
"""
# Optimizing tier only, compiled before the timed region: the most favourable setting for V8.
NODE_FLAGS = ["--no-warnings", "--no-liftoff", "--no-wasm-lazy-compilation"]


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def must(cmd, **kw):
    r = run(cmd, **kw)
    if r.returncode != 0:
        sys.exit(f"failed ({r.returncode}): {' '.join(map(str, cmd))}\n{r.stdout[-2000:]}\n{r.stderr[-4000:]}")
    return r


def geomean(v):
    return math.exp(sum(map(math.log, v)) / len(v)) if v else float("nan")


class Work:
    def __init__(self, root):
        self.root = os.path.abspath(root)

    def p(self, *a):
        return os.path.join(self.root, *a)

    def names(self):
        return sorted(os.path.basename(f)[:-5] for f in glob.glob(self.p("wasm-lime1", "verify", "*.wasm")))

    def expected(self, name):
        """libsodium's reference output; tests that end the process themselves print no trailer."""
        with open(self.p("exp", name + ".exp"), "rb") as f:
            exp = f.read()
        return {exp, exp + b"--- SUCCESS ---\n"} if exp else {b"--- SUCCESS ---\n"}


# ---- build ----

def cmd_build(a):
    w = Work(a.work)
    os.makedirs(w.p("exp"), exist_ok=True)
    src = os.path.abspath(a.libsodium)
    for f in glob.glob(os.path.join(src, "test/default/*.exp")):
        shutil.copy(f, w.p("exp"))
    # clang's SLP vectorizer slows scalar ARX code down; AOT-C is compiled without it, so native C is
    # also built that way to show how much of a result is due to the flag.
    noslp = w.p("src-noslp")
    shutil.rmtree(noslp, ignore_errors=True)
    shutil.copytree(src, noslp, ignore=shutil.ignore_patterns(".git", ".zig-cache", "zig-out"))
    with open(os.path.join(noslp, "build.zig")) as f:
        zig_build = f.read()
    if zig_build.count('"-fvisibility=hidden",') != 1:
        sys.exit("libsodium's build.zig changed: cannot add -fno-slp-vectorize")
    with open(os.path.join(noslp, "build.zig"), "w") as f:
        f.write(zig_build.replace('"-fvisibility=hidden",', '"-fvisibility=hidden", "-fno-slp-vectorize",'))
    jobs = [("native", None), ("native-noslp", None)] + [(f"wasm-{k}", v) for k, v in FEATURES.items()]
    if a.wasm_from:
        for k in FEATURES:
            shutil.copytree(os.path.join(a.wasm_from, f"wasm-{k}"), w.p(f"wasm-{k}"), dirs_exist_ok=True)
        jobs = jobs[:2]
    for d, cpu in jobs:
        tree, slp = (noslp, ["-fno-slp-vectorize"]) if d == "native-noslp" else (src, [])
        target = ["-Dtarget=wasm32-wasi", f"-Dcpu={cpu}"] if cpu else ["-Dcpu=native"]
        ext = ".wasm" if cpu else ""
        for it in TIERS:
            pre = w.p(".zig", d, str(it))
            must([a.zig, "build", "-Doptimize=ReleaseFast", "-Denable_benchmarks=true", f"-Diterations={it}", *target, "--prefix", pre], cwd=tree)
            os.makedirs(w.p(d, str(it)), exist_ok=True)
            for f in glob.glob(os.path.join(pre, "bin", "*" + ext)):
                if not f.endswith((".exp", ".sh")):
                    shutil.copy(f, w.p(d, str(it)))
        os.makedirs(w.p(d, "verify"), exist_ok=True)
        # Unbuffered native stdout: two tests leave through _exit() in a signal handler.
        unbuf = w.p("unbuffered.h")
        with open(unbuf, "w") as f:
            f.write("#include <stdio.h>\n__attribute__((constructor)) static void unbuffer(void) { setvbuf(stdout, 0, _IONBF, 0); }\n")
        zt = ["-target", "wasm32-wasi", "-mcpu=" + cpu] if cpu else ["-mcpu=native", "-include", unbuf]

        def one(c):
            n = os.path.basename(c)[:-2]
            must([a.zig, "cc", *zt, "-O3", *slp, "-DBROWSER_TESTS", "-w", "-I" + os.path.join(src, "src/libsodium/include"),
                  "-I" + os.path.join(pre, "include"), "-I" + os.path.join(src, "test/quirks"), c,
                  os.path.join(pre, "lib/libsodium.a"), "-o", w.p(d, "verify", n + ext)])
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            list(ex.map(one, sorted(glob.glob(os.path.join(src, "test/default/*.c")))))
        print(f"{d}: {len(glob.glob(w.p(d, 'verify', '*')))} tests x {TIERS} iterations + verification")


# ---- AOT ----

def cmd_aot(a):
    w = Work(a.work)
    os.makedirs(w.p("aot"), exist_ok=True)
    host = w.p("aot", "wasi_host.c")
    with open(host, "w") as f:
        f.write(WASI_HOST)
    # Tuning for the host CPU; strict IEEE-754 (the emitted C also refuses -ffast-math).
    tune = "-mcpu=native" if platform.machine() in ("arm64", "aarch64") else "-march=native"
    cflags = ["-std=c11", "-D_GNU_SOURCE", "-O3", tune, "-fno-fast-math", "-ffp-contract=off",
              "-Wall", "-Wextra", "-Wno-unused-function", "-Werror"]
    if "clang" in run([a.cc, "--version"]).stdout:
        cflags.append("-fno-slp-vectorize")
    if sys.platform != "darwin":  # Apple's compilers always probe large frames
        cflags.append("-fstack-clash-protection")
    todo = []
    for feat in FEATURES:
        for build in [str(t) for t in TIERS] + ["verify"]:
            for wasm in sorted(glob.glob(w.p(f"wasm-{feat}", build, "*.wasm"))):
                for mode in AOT_MODES:
                    if feat == "wide" and mode == "aot-relaxed":
                        continue
                    todo.append((feat, build, wasm, mode))

    def one(t):
        feat, build, wasm, mode = t
        n = os.path.basename(wasm)[:-5]
        d = w.p("aot", feat, build, mode)
        os.makedirs(d, exist_ok=True)
        c = os.path.join(d, n + ".c")
        t0 = time.perf_counter()
        r = run([a.emit, wasm, c])
        t1 = time.perf_counter()
        if not r.stdout.startswith("status=0 "):
            return n, feat, build, mode, f"emit: {r.stdout.strip()} {r.stderr.strip()}", 0, 0, 0
        r = run([a.cc, *cflags, *AOT_MODES[mode], f'-DMODC="{c}"', host, "-o", os.path.join(d, n)])
        t2 = time.perf_counter()
        size = os.path.getsize(c)
        os.unlink(c)
        return n, feat, build, mode, r.stderr[:600] if r.returncode else "", t1 - t0, t2 - t1, size
    bad, stats = [], {}
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        for n, feat, build, mode, err, te, tc, size in ex.map(one, todo):
            if err:
                bad.append(f"{feat}/{build}/{mode}/{n}: {err}")
            elif mode == "aot" and build == "100":
                stats[f"{feat}/{n}"] = {"emit_ms": te * 1e3, "cc_ms": tc * 1e3, "c_bytes": size}
    with open(w.p("aot_compile.json"), "w") as f:
        json.dump({"cc": run([a.cc, "--version"]).stdout.split("\n")[0], "cflags": cflags, "jobs": a.jobs, "stats": stats}, f, indent=1)
    print(f"aot: {len(todo) - len(bad)}/{len(todo)} executables ({' '.join(cflags)})")
    for b in bad[:20]:
        print("  FAIL", b)
    return 1 if bad else 0


# ---- engines ----

def engines(a, w, feat):
    e = {"native": lambda b, n: [w.p("native", b, n)], "native-noslp": lambda b, n: [w.p("native-noslp", b, n)]}
    for mode in AOT_MODES:
        if os.path.isdir(w.p("aot", feat, "verify", mode)):
            e[mode] = lambda b, n, mode=mode: [w.p("aot", feat, b, mode, n)]
    wasm = lambda b, n: w.p(f"wasm-{feat}", b, n + ".wasm")
    if a.cw_jit:
        e["jit"] = lambda b, n: [a.cw_jit, "run", wasm(b, n)]
    if a.node and feat == "lime1":  # V8 has no wide-arithmetic
        host = w.p("node_host.mjs")
        with open(host, "w") as f:
            f.write(NODE_HOST)
        e["node"] = lambda b, n: [a.node, *NODE_FLAGS, host, wasm(b, n)]
    if a.wasmtime:
        extra = ["-W", "wide-arithmetic=y"] if feat == "wide" else []
        e["wasmtime"] = lambda b, n: [a.wasmtime, "run", *extra, wasm(b, n)]
    return e


def cmd_verify(a):
    w = Work(a.work)
    out = {}
    for feat in FEATURES:
        for eng, cmd in engines(a, w, feat).items():
            res = {}
            for n in w.names():
                r = subprocess.run(cmd("verify", n), capture_output=True, timeout=600)
                if r.returncode == 0 and r.stdout in w.expected(n):
                    res[n] = "pass"
                elif r.returncode == 0:
                    res[n] = "wrong output"
                else:
                    res[n] = f"exit {r.returncode}"
            out[f"{feat}/{eng}"] = res
            bad = {n: v for n, v in res.items() if v != "pass"}
            print(f"{feat:6} {eng:12} {len(res) - len(bad):3}/{len(res)} exact  {bad or ''}", flush=True)
    with open(w.p("verify.json"), "w") as f:
        json.dump(out, f, indent=1)


def one_ps(cmd, pin):
    """One timed run, or None if it failed, ran out of time or was interpreted instead of compiled."""
    try:
        r = run((["taskset", "-c", str(pin)] if pin is not None else []) + cmd, timeout=300)
    except subprocess.TimeoutExpired:
        return None
    if "using the interpreter" in r.stderr:
        return None
    s = r.stdout.strip()
    return int(s) if r.returncode == 0 and s.isdigit() else None


def cmd_bench(a):
    w = Work(a.work)
    cpu = run(["sysctl", "-n", "machdep.cpu.brand_string"]).stdout.strip() if sys.platform == "darwin" else \
        re.search(r"model name\s*: (.*)", open("/proc/cpuinfo").read()).group(1)
    ver = {"node": run([a.node, "--version"]).stdout.strip() if a.node else None,
           "wasmtime": run([a.wasmtime, "--version"]).stdout.strip() if a.wasmtime else None}
    old = {}
    if a.add:  # more trials for every test of an earlier run
        with open(w.p("bench.json")) as f:
            old = json.load(f)
        if old["cpu"] != cpu or old["versions"] != ver:
            sys.exit("--add: bench.json comes from another CPU or other engine versions")
    rows, comp = dict(old.get("rows", {})), dict(old.get("compile", {}))

    def save():  # after every test, so an interrupted run keeps its results
        with open(w.p("bench.json"), "w") as f:
            json.dump({"cpu": cpu, "os": platform.platform(), "trials": a.trials + old.get("trials", 0), "versions": ver, "rows": rows, "compile": comp}, f, indent=1)

    for feat in FEATURES:
        eng = engines(a, w, feat)
        if feat == "wide":
            eng.pop("jit", None)  # the JIT hands wide-arithmetic modules to its interpreter
        for n in w.names():
            before = old.get("rows", {}).get(f"{feat}/{n}")
            if before:
                it = str(before["iterations"])
            else:
                probe = one_ps(eng["native"]("100" if n not in SLOW else "3", n), a.pin) or 0
                it = "3" if probe >= 20e9 else "100" if probe >= 50e6 else "5000"
            v = {e: list(before[e]) if before else [] for e in eng}
            for _ in range(a.trials):  # engines interleaved within each round
                for e, cmd in eng.items():
                    v[e].append(one_ps(cmd(it, n), a.pin))
            rows[f"{feat}/{n}"] = {"iterations": int(it), **{e: x for e, x in v.items()}}
            best = {e: min(x) / 1e6 if None not in x else None for e, x in v.items()}
            print(f"{feat} {n:32} x{it:5}", *(f"{e}={m:.2f}us" if m is not None else f"{e}=FAIL" for e, m in best.items()), flush=True)
            save()
    for n in w.names():
        wasm = w.p("wasm-lime1", "100", n + ".wasm")
        c = {"wasm_bytes": os.path.getsize(wasm)}
        if a.node:
            c["node_ms"] = statistics.median(int(run([a.node, *NODE_FLAGS, w.p("node_host.mjs"), wasm, "--compile"]).stdout) for _ in range(3)) / 1e6
        if a.wasmtime:
            t = []
            for _ in range(3):
                t0 = time.perf_counter()
                must([a.wasmtime, "compile", "-C", "cache=n", wasm, "-o", w.p("tmp.cwasm")])
                t.append(time.perf_counter() - t0)
            c["wasmtime_ms"] = statistics.median(t) * 1e3
        comp[n] = c
    save()


def cmd_startup(a):
    """Wall time of a whole process for `misuse`, a test that does no measurable work."""
    w = Work(a.work)
    eng = engines(a, w, "lime1")
    if a.wasmtime:  # `wasmtime run` would otherwise load the compiled module from its cache
        eng["wasmtime"] = lambda b, n: [a.wasmtime, "run", "-C", "cache=n", w.p("wasm-lime1", b, n + ".wasm")]
    t = {e: [] for e in eng}
    pin = ["taskset", "-c", str(a.pin)] if a.pin is not None else []
    for _ in range(a.trials):
        for e, cmd in eng.items():
            t0 = time.perf_counter()
            must(pin + cmd("5000", "misuse"))
            t[e].append((time.perf_counter() - t0) * 1e3)
    print("| Engine | median (ms) | min (ms) |\n|---|---:|---:|")
    for e, x in t.items():
        print(f"| {LABEL[e]} | {statistics.median(x):.1f} | {min(x):.1f} |")


# Native time per iteration above ~20 ms: probed with the 3-iteration build.
SLOW = {"box7", "box8", "core3", "core_ed25519", "core_ristretto255", "pqsign_slhdsa_sha2128s", "pwhash_argon2i",
        "pwhash_argon2id", "pwhash_scrypt", "pwhash_scrypt_ll", "sign"}


# ---- report ----

# Primitive -> every test whose time it dominates (full-match patterns).
FAMILIES = {
    "Ed25519": r"sign2?|core_ed25519|core_ed25519_h2c|ed25519_convert|scalarmult_ed25519",
    "Ristretto255": r"core_ristretto255|core_ristretto255_h2c|scalarmult_ristretto255",
    "X25519": r"scalarmult\d?|kx",
    "box (X25519 + XSalsa20-Poly1305)": r"box.*",
    "ChaCha20": r"chacha20|xchacha20",
    "Poly1305": r"onetimeauth7?",
    "AEAD: ChaCha20-Poly1305": r"aead_x?chacha20.*|secretstream.*",
    "AEAD: AEGIS": r"aead_aegis.*",
    "BLAKE2b": r"generichash\d?|kdf",
    "SHA-2, HMAC, HKDF": r"hash3?|auth\d?|kdf_hkdf\d?",
    "SHA-3, SHAKE, TurboSHAKE": r"hash_sha3.*|xof.*|core_keccak1600",
    "Argon2": r"pwhash_argon2.*",
    "scrypt": r"pwhash_scrypt.*",
    "ML-KEM, X-Wing": r"kem.*",
    "ML-DSA": r"pqsign_mldsa.*",
    "SLH-DSA": r"pqsign_slhdsa.*",
}

def cmd_report(a):
    w = Work(a.work)
    d = json.load(open(w.p("bench.json")))
    ver = json.load(open(w.p("verify.json")))
    print(f"{d['cpu']} · {d['os']} · {d['versions']} · minimum of {d['trials']} interleaved runs\n")
    for feat in FEATURES:
        rows = {k.split("/")[1]: v for k, v in d["rows"].items() if k.startswith(feat + "/")}
        eng = [e for e in LABEL if any(e in r for r in rows.values())]
        best, dropped = {}, {}
        for n, r in rows.items():
            wrong = [e for e in eng if ver.get(f"{feat}/{e}", {}).get(n) != "pass"]
            if wrong:
                dropped[n] = "not verified on " + ", ".join(wrong)
            elif any(None in r[e] for e in eng):
                dropped[n] = "failed run"
            elif min(min(r[e]) for e in eng) * r["iterations"] < a.min_us * 1e6:
                dropped[n] = f"under {a.min_us} us of work in {r['iterations']} iterations"
            else:
                best[n] = {e: min(r[e]) / 1e6 for e in eng}
        print(f"### `{feat}`: {len(best)} tests\n")
        print("| Test | " + " | ".join(LABEL[e] + (" (µs)" if e == "native" else "") for e in eng) + " |")
        print("|---|" + "---:|" * len(eng))
        for n, m in best.items():
            print(f"| `{n}` | {m['native']:.3g} | " + " | ".join(f"{m[e] / m['native']:.2f}x" for e in eng[1:]) + " |")
        print("| **geomean vs native** | 1.00x | " + " | ".join(f"**{geomean([m[e] / m['native'] for m in best.values()]):.3f}x**" for e in eng[1:]) + " |")
        print("\nBy primitive, geomean time relative to native C:\n")
        print("| Primitive | tests | " + " | ".join(LABEL[e] for e in eng[1:]) + " |")
        print("|---|---:|" + "---:|" * (len(eng) - 1))
        for fam, pat in FAMILIES.items():
            ms = [m for n, m in best.items() if re.fullmatch(pat, n)]
            if ms:
                print(f"| {fam} | {len(ms)} | " + " | ".join(f"{geomean([m[e] / m['native'] for m in ms]):.2f}x" for e in eng[1:]) + " |")
        print("\nAOT-C (guard) against each engine; ratio < 1 means AOT-C is faster, ties are within 2%:\n")
        print("| Against | geomean time ratio | faster | tie | slower |\n|---|---:|---:|---:|---:|")
        for e in eng:
            if e == "aot":
                continue
            q = [m["aot"] / m[e] for m in best.values()]
            print(f"| {LABEL[e]} | {geomean(q):.3f}x | {sum(x < .98 for x in q)} | {sum(.98 <= x <= 1.02 for x in q)} | {sum(x > 1.02 for x in q)} |")
        print("\nNot in the table:", "; ".join(f"`{n}` ({why})" for n, why in sorted(dropped.items())) or "none", "\n")
    s = json.load(open(w.p("aot_compile.json")))
    v = [x for k, x in s["stats"].items() if k.startswith("lime1/")]
    c = d["compile"].values()
    print(f"Compile time per module (median): emit C {statistics.median(x['emit_ms'] for x in v):.1f} ms, "
          f"{s['cc']} {statistics.median(x['cc_ms'] for x in v):.0f} ms with {s['jobs']} parallel jobs; "
          f"V8 {statistics.median(x['node_ms'] for x in c):.1f} ms; wasmtime compile {statistics.median(x['wasmtime_ms'] for x in c):.1f} ms")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest="cmd", required=True)
    for name, fn in (("build", cmd_build), ("aot", cmd_aot), ("verify", cmd_verify), ("bench", cmd_bench), ("startup", cmd_startup), ("report", cmd_report)):
        p = sp.add_parser(name)
        p.set_defaults(fn=fn)
        p.add_argument("--work", required=True)
        p.add_argument("--jobs", type=int, default=os.cpu_count())
        if name == "build":
            p.add_argument("--libsodium", required=True)
            p.add_argument("--zig", default="zig")
            p.add_argument("--wasm-from", help="reuse the Wasm binaries of another work directory")
        if name == "aot":
            p.add_argument("--emit", required=True)
            p.add_argument("--cc", default="clang")
        if name in ("verify", "bench", "startup"):
            p.add_argument("--cw-jit")
            p.add_argument("--node")
            p.add_argument("--wasmtime")
        if name in ("bench", "startup"):
            p.add_argument("--trials", type=int, default=5 if name == "bench" else 30)
            p.add_argument("--pin", type=int)
        if name == "bench":
            p.add_argument("--add", action="store_true", help="add the trials to those already in bench.json")
        if name == "report":
            p.add_argument("--min-us", type=float, default=100.0, help="least measured work per run")
    a = ap.parse_args()
    return a.fn(a)


if __name__ == "__main__":
    sys.exit(main())
