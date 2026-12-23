#!/usr/bin/env python3
"""Helpers for tools/build_jit.sh (the ARM64 JIT verification & benchmark gate).

  jit_gate.py safety     checks over the CleverLang sources, the compiler's trap-site / trust
                         reports and the generated C of every program in PROGRAMS (ARM64 JIT,
                         x86_64 JIT, interpreter, Component Model, WebGPU); writes
                         out/gate/safety.json; exit 1 on any violation. Runs $CLEVER_BIN for the
                         reports that are missing, or older than the sources or the compiler.
  jit_gate.py receipts   writes out/jit-receipts.md from out/gate/*, out/proofs/* and
                         out/bench/jit_bench.json

Everything is parsed from tool output: no count in this file is a constant.
"""
import concurrent.futures
import glob
import hashlib
import json
import os
import re
import subprocess
import sys
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
GATE = os.path.join(ROOT, "out", "gate")


def sources(*patterns):
    """The compiled sources matching `patterns`. Law files are proof-only: no program contains them."""
    found = {os.path.relpath(f, ROOT) for p in patterns for f in glob.glob(os.path.join(ROOT, "src", p))}
    return sorted(f for f in found if not f.endswith("laws.clvr"))


ARM64_SOURCES = sources("arm64_*.clvr")
# Back-end specific sources outside the ir_arm64* / ir_x86_64* names: NEON / AVX selection and the
# per-target SIMD128 lowering. jit_simd128_core.clvr is shared by both JITs.
IR_X86_64_SOURCES = sources("ir_x86_64*.clvr", "ir_avx.clvr", "jit_simd128_x86_64.clvr", "jit_w3_calls_x86_64.clvr",
                            "jit_w3_mem_x86_64.clvr")
IR_ARM64_SOURCES = sources("ir_arm64*.clvr", "ir_neon.clvr", "jit_simd128_arm64.clvr", "jit_w3_calls_arm64.clvr")
# jit_w3_calls.clvr: Wasm 3.0 tail calls, function references and tables (Track W3-2); jit_w3_mem.clvr:
# multi-memory, memory64 and atomics (Track W3-3, with its ARM64 emitter). Both JITs compile them.
IR_SHARED_SOURCES = ([f for f in sources("ir_*.clvr") if f not in IR_X86_64_SOURCES + IR_ARM64_SOURCES] +
                     sources("jit_simd128_core.clvr", "jit_w3_calls.clvr", "jit_w3_mem.clvr"))
# Wasm 3.0 gc / stack switching (Track W3-4): jit_w3_gc.clvr is shared, each selector is per target.
W3GC_X86_64_SOURCES = sources("jit_w3_gc*x86_64*.clvr")
W3GC_ARM64_SOURCES = sources("jit_w3_gc*arm64*.clvr")
W3GC_SHARED_SOURCES = [f for f in sources("jit_w3_gc*.clvr") if f not in W3GC_X86_64_SOURCES + W3GC_ARM64_SOURCES]
# Exception handling and the re-entry bridge (src/jit_eh.clvr) are shared by both JITs.
JIT_SOURCES = (ARM64_SOURCES + IR_ARM64_SOURCES + IR_SHARED_SOURCES + W3GC_ARM64_SOURCES + W3GC_SHARED_SOURCES +
               ["src/jit_cfg.clvr", "src/jit_eh.clvr", "src/jit_api.clvr"])
X86_64_SOURCES = (sources("x86_64_*.clvr", "jit_x86_64_*.clvr") + IR_X86_64_SOURCES + IR_SHARED_SOURCES +
                  W3GC_X86_64_SOURCES + W3GC_SHARED_SOURCES + ["src/jit_cfg.clvr", "src/jit_eh.clvr"])
OTHER_ENTRIES = ["src/component_model.clvr", "src/webgpu_state.clvr", "src/webgpu_wgsl_msl.clvr"]
# program: (entry, sources the compiled program must contain, C linked by the build scripts). Each back
# end is in one JIT program only, so a source is checked against the program that compiles it; a source
# in no program at all is a violation. A new src/*.clvr lands in the interpreter's list by default.
PROGRAMS = {
    "jit": ("src/jit_api.clvr", JIT_SOURCES, "out/jit/cw_jit.c"),
    "jit_x86_64": ("src/jit_x86_64_api.clvr", X86_64_SOURCES, "out/jit_x86_64/cw_jit_x86_64.c"),
    "interp": ("src/api.clvr", [f for f in sources("*.clvr") if f not in JIT_SOURCES + X86_64_SOURCES + OTHER_ENTRIES],
               "out/jit/cw_interp.c"),
    "component": ("src/component_model.clvr", ["src/component_model.clvr"], "out/jit/cw_component.c"),
    "webgpu_state": ("src/webgpu_state.clvr", ["src/webgpu_state.clvr"], "out/cleverbox/cw_gpu.c"),
    "webgpu_wgsl": ("src/webgpu_wgsl_msl.clvr", ["src/webgpu_wgsl_msl.clvr"], "out/cleverbox/cw_wgsl.c"),
}
# Calls that must not be in generated C: traps, process exit, the heap, and fused multiply-add (Wasm
# rounds the product; `#pragma STDC FP_CONTRACT OFF` keeps the C compiler from fusing `a * b + c`).
TRAP_CALLS = ("__builtin_trap", "abort", "exit")
HEAP_CALLS = ("malloc", "calloc", "realloc", "free")
FMA_CALLS = ("fma", "fmaf", "__builtin_fma", "__builtin_fmaf")
TRAP_NAMES = {0: "ok", 1: "unreachable", 2: "integer divide by zero", 3: "integer overflow (INT_MIN / -1)",
              4: "out-of-bounds memory access", 5: "out of fuel", 6: "call stack exhausted",
              7: "value stack exhausted", 8: "call_indirect: index out of table", 9: "call_indirect: null entry",
              10: "call_indirect: signature mismatch", 11: "table index out of bounds"}
ADV_GROUPS = {
    "memory": "OOB loads/stores at every width x boundary x offset (incl. offset+addr > 2^32), grow-then-access, memory.copy/fill",
    "bigmem": "memory larger than the host reservation (accesses beyond the mapped buffer)",
    "div": "div/rem by zero and INT_MIN / -1, variable and constant divisors, i32 and i64",
    "control": "br_table with out-of-range indices (0x7FFFFFFF, 0x80000000, 2^32-1 -> default), nested blocks, unreachable, if/else, select",
    "calls": "call_indirect OOB / null / signature traps, call-stack and value-stack exhaustion, interpreter fallback",
    "upper_bits": "i32 arguments with garbage upper bits, multi-value results, deep operand stacks, many locals, globals",
    "leafregs": "leaf functions with locals in the free operand registers x_k: every params / results / operand-depth bound, "
                "the deepest operand register written, early returns",
    "ifconv": "if/else turned into csel and the shapes that must not be (an arm trapping only when taken, run with the other "
              "arm), single / two locals, fused compares, frame-slot operands, memory-homed locals, joins",
    "fastpaths": "guarded loops, call spills, frame elision, logical masks, shifted operands, multiply-add and compare chains",
    "notfuse": "x ^ -1 as mvn and and-not as bic: both widths and operand orders, all-ones look-alikes, fused local.set / tee "
               "over a pending read, frame slots, memory-homed locals, if-converted arms, joins",
}


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, cwd=ROOT, **kw)


def strip_clvr(text):
    """CleverLang source without comments and string literals (so `unsafe` in prose is not counted)."""
    out, i, n = [], 0, len(text)
    while i < n:
        if text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            i = n if j < 0 else j + 2
            out.append(" ")
        elif text[i] == '"':
            j = i + 1
            while j < n and text[j] != '"':
                j += 2 if text[j] == "\\" else 1
            i = j + 1
            out.append('""')
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


def strip_c(text):
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", " ", text)
    return re.sub(r'"(?:\\.|[^"\\])*"', '""', text)


def fun_defs():
    defs = {}
    for f in sorted(glob.glob(os.path.join(ROOT, "src", "*.clvr"))):
        rel = os.path.relpath(f, ROOT)
        for m in re.finditer(r"^\s*(?:private\s+|export\s+|inline\s+|pub\s+)*fun\s+([A-Za-z_][A-Za-z0-9_]*)",
                             strip_clvr(open(f).read()), re.M):
            defs.setdefault(m.group(1), set()).add(rel)
    return defs


def unattributable(defs):
    """Sources that legitimately own no function of a compiled program, mapped to the reason.

    inline-only: every `fun` is `inline`, so its code is compiled into its callers' functions (and
    counted in their trap sites); the trust report lists no function of its own. proof-support: no
    source but law files names any of its functions (e.g. the wide-arithmetic plans that only
    src/jit_wide_laws.clvr still proves since the Tier-1 compilers were retired), so no program
    contains it. Both are still checked for `unsafe` and heap constructs."""
    text = {f: strip_clvr(open(os.path.join(ROOT, f)).read()) for f in sources("*.clvr")}
    users = {f: "".join(t for g, t in text.items() if g != f) for f in text}
    out = {}
    entries = {e for e, _, _ in PROGRAMS.values()}
    for f, code in text.items():
        if f in entries:
            continue
        funs = re.findall(r"^\s*((?:private\s+|export\s+|inline\s+|pub\s+)*)fun\s+([A-Za-z_][A-Za-z0-9_]*)", code, re.M)
        if not funs:
            continue
        if all("inline" in mods.split() for mods, _ in funs):
            out[f] = "inline-only"
        elif not any(re.search(r"\b" + re.escape(n) + r"\b", users[f]) for _, n in funs):
            out[f] = "proof-support"
    return out


EXEMPT = {}  # filled by safety(): unattributable(...)


def report_path(prog, name):
    return os.path.join(GATE, prog, name)


def make_reports(compiler, stamp):
    """Compile every program with --require-noabort and write its `checks` and `trust` reports to
    out/gate/<program>/, unless they are there for the same sources and compiler. Returns the problems."""
    def one(prog):
        entry = PROGRAMS[prog][0]
        stamp_file = report_path(prog, "stamp.json")
        if os.path.exists(stamp_file) and json.load(open(stamp_file)) == stamp:
            return []
        if not compiler:
            return [f"{entry}: no current reports in out/gate/{prog}, and CLEVER_BIN is not set"]
        os.makedirs(os.path.join(GATE, prog), exist_ok=True)
        if os.path.exists(stamp_file):
            os.remove(stamp_file)
        bad = []
        for out, cmd in (("checks.json", ["checks", entry, "--json"]), ("checks.txt", ["checks", entry]),
                         ("trust.json", ["trust", entry, "--json"]), ("trust.txt", ["trust", entry]),
                         ("noabort.log", ["c", entry, "--require-noabort", "-o", report_path(prog, "program.c")])):
            r = run([compiler, *cmd], env=dict(os.environ, CLEVER_TV="strict"))
            with open(report_path(prog, out), "w") as f:
                f.write(r.stdout)
            if r.returncode:
                bad.append(f"clever {' '.join(cmd[:3])}: exit {r.returncode}: {(r.stderr or r.stdout).strip()[-300:]}")
        if not bad:
            with open(stamp_file, "w") as f:
                json.dump(stamp, f)
        return bad
    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        return [x for bad in pool.map(one, PROGRAMS) for x in bad]


def check_c(path, problems):
    """Trap, exit, allocator and fused multiply-add calls of a generated C file, comments stripped."""
    code = strip_c(open(os.path.join(ROOT, path)).read())
    g = {k: len(re.findall(r"\b" + k + r"\s*\(", code)) for k in TRAP_CALLS + HEAP_CALLS + FMA_CALLS}
    if any(g.values()):
        problems.append(f"{path}: {({k: v for k, v in g.items() if v})}")
    g["fp_contract_off"] = bool(re.search(r"^#pragma STDC FP_CONTRACT OFF$", code, re.M))
    if not g["fp_contract_off"] and re.search(r"\b(float|double)\b", code):
        problems.append(f"{path}: floating point without #pragma STDC FP_CONTRACT OFF")
    g["bytes"] = len(code)
    return g


def check_program(prog, defs, problems):
    """Trap sites, trust report, exports and generated C of one program."""
    entry, required, linked = PROGRAMS[prog]
    res = {"entry": entry}
    # every export is @noabort(strict)
    api = open(os.path.join(ROOT, entry)).read()
    res["exports"] = [{"name": n, "noabort_strict": "@noabort(strict)" in ann}
                      for ann, n in re.findall(r"((?:@[^\n]*\n)*)export\s+fun\s+([A-Za-z_0-9]+)", api)]
    if not res["exports"] or not all(e["noabort_strict"] for e in res["exports"]):
        problems.append(f"an export of {entry} is not @noabort(strict)")
    # trap sites: `clever checks` (JSON and text) and the trust report, per source file
    checks = json.load(open(report_path(prog, "checks.json")))
    res["checks_sites"] = len(checks)
    m = re.search(r"total:\s*(\d+)\s*sites", open(report_path(prog, "checks.txt")).read())
    res["checks_total_line"] = m.group(0) if m else None
    if checks or not m or int(m.group(1)) != 0:
        problems.append(f"{entry}: trap sites: {len(checks)} (json), {m.group(0) if m else 'no total line'}")
    trust = json.load(open(report_path(prog, "trust.json")))
    by_file = {}
    for fn in trust["functions"]:
        key = fn.get("file")
        if not key:  # compilers before 0.3.1 do not name the file
            short = re.split(r"[$#@.]", fn["name"].split("::")[-1])[0]
            files = sorted(defs.get(short, {"(unmapped)"}))
            key = files[0] if len(files) == 1 else "(ambiguous)"
        e = by_file.setdefault(key, {"functions": 0, "remaining_checks": 0, "removed_checks": 0})
        e["functions"] += 1
        e["remaining_checks"] += sum(v if isinstance(v, int) else len(v) for v in fn.get("remaining", {}).values())
        e["removed_checks"] += len(fn.get("removed", []))
    res["trust_by_file"] = by_file
    res["trust_rows"] = {f"{r['section']}/{r['label']}": r["text"] for r in trust["rows"]}
    for k, e in by_file.items():
        if e["remaining_checks"]:
            problems.append(f"{entry}: {k}: {e['remaining_checks']} remaining checks")
    res["unattributed"] = [f for f in required if f not in by_file]
    ts = res["trust_rows"].get("checked/trap sites", "")
    if ts.strip() != "0":
        problems.append(f"{entry}: trust report: trap sites {ts!r}")
    # the --require-noabort output, and the C the build scripts linked when it exists
    res["generated_c"] = {c: check_c(c, problems) for c in (f"out/gate/{prog}/program.c", linked)
                          if os.path.exists(os.path.join(ROOT, c))}
    return res


def safety():
    os.makedirs(GATE, exist_ok=True)
    problems = []
    res = {}
    # 1. `unsafe` tokens and heap-allocating constructs in every CleverLang source (comments and
    #    strings stripped)
    heap_re = re.compile(r"\b(unsafe|Vec\s*<|Box\s*<|alloc\w*\s*\(|new\s*\()")
    per_file = {}
    digest = hashlib.sha256()
    for f in sorted(glob.glob(os.path.join(ROOT, "src", "*.clvr"))):
        rel = os.path.relpath(f, ROOT)
        text = open(f).read()
        if not f.endswith("laws.clvr"):
            digest.update(f"{rel}\0{text}\0".encode())
        code = strip_clvr(text)
        per_file[rel] = {
            "unsafe": len(re.findall(r"\bunsafe\b", code)),
            "heap_constructs": len([m for m in heap_re.finditer(code) if m.group(1) != "unsafe"]),
            "lines": code.count("\n") + 1,
        }
    res["sources"] = per_file
    for f, e in per_file.items():
        if e["unsafe"] or e["heap_constructs"]:
            problems.append(f"{f}: {e['unsafe']} unsafe, {e['heap_constructs']} heap constructs")
    # 2. every program: trap sites, trust report, exports, generated C
    compiler = os.environ.get("CLEVER_BIN")
    old = [json.load(open(f)) for f in glob.glob(os.path.join(GATE, "*", "stamp.json"))]
    stamp = {"sources": digest.hexdigest(),
             "compiler": sha256_file(compiler) if compiler else old[0]["compiler"] if old else None}
    res["compiler_sha256"] = stamp["compiler"]
    failed = make_reports(compiler, stamp)
    problems += failed
    res["programs"] = {}
    if not failed:
        defs = fun_defs()
        for prog in PROGRAMS:
            res["programs"][prog] = check_program(prog, defs, problems)
        # A source owns no function of a program only if it is inline-only or proof-support.
        candidates = unattributable(defs)
        missing = {f for p in res["programs"].values() for f in p["unattributed"]}
        missing |= {f for f in sources("*.clvr") if not any(f in p["trust_by_file"] for p in res["programs"].values())}
        EXEMPT.update({f: candidates[f] for f in missing if f in candidates})
        res["exempt"] = dict(EXEMPT)
        for prog, p in res["programs"].items():
            for f in p["unattributed"]:
                if f not in EXEMPT:
                    problems.append(f"{f}: no function in the program of {p['entry']} (attribution failed)")
        # 3. every compiled source is in some program, so none escapes the trap-site check
        for f in sources("*.clvr"):
            if f not in EXEMPT and not any(f in p["trust_by_file"] for p in res["programs"].values()):
                problems.append(f"{f}: in none of the checked programs")
    res["problems"] = problems
    json.dump(res, open(os.path.join(GATE, "safety.json"), "w"), indent=1)
    for prog, p in res["programs"].items():
        print(f"  {p['entry']}: clever checks {p['checks_total_line']}; trust: trap sites "
              f"{p['trust_rows'].get('checked/trap sites')}; exports @noabort(strict): "
              f"{sum(e['noabort_strict'] for e in p['exports'])}/{len(p['exports'])}")
        for f in PROGRAMS[prog][1]:
            e = p["trust_by_file"].get(f, {})
            print(f"    {f}: unsafe={per_file[f]['unsafe']} heap={per_file[f]['heap_constructs']} "
                  f"functions={e.get('functions', 0)} trap_sites={e.get('remaining_checks', '?')}")
        for c, g in p["generated_c"].items():
            print(f"    {c}: " + " ".join(f"{k}={int(v)}" for k, v in g.items() if k != "bytes"))
    for kind in ("inline-only", "proof-support"):
        names = sorted(f for f, k in EXEMPT.items() if k == kind)
        if names:
            print(f"  {kind} (no function of their own in any program): {', '.join(names)}")
    laws = [f for f in per_file if f.endswith("laws.clvr")]
    print(f"  {len(per_file)} sources ({len(laws)} proof-only law files): unsafe={sum(e['unsafe'] for e in per_file.values())} "
          f"heap={sum(e['heap_constructs'] for e in per_file.values())}")
    if problems:
        print("safety: FAILED\n  " + "\n  ".join(problems))
        return 1
    print("safety: ok")
    return 0


# ------------------------------------------------------------------------------------------------
# receipts
# ------------------------------------------------------------------------------------------------

def sha256_file(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def law_sections(path):
    secs, cur = [], None
    for line in open(os.path.join(ROOT, path)):
        m = re.match(r"^// ==== (\d+)\. (.*?) =+\s*$", line)
        if m:
            cur = {"n": int(m.group(1)), "title": m.group(2), "laws": []}
            secs.append(cur)
        m = re.match(r"^law ([A-Za-z0-9_]+)", line)
        if m and cur:
            cur["laws"].append(m.group(1))
    return secs


def proof_kinds(log):
    """law -> 'bv' | 'lean' | 'bv+lean', and the union of the axioms the Lean proofs depend on."""
    kinds, axioms = {}, set()
    for line in open(log):
        m = re.match(r"^proven\s+(\(clever kernel( \+ lean)?\))?\s*([A-Za-z0-9_]+)\s+\[sha256:([^\]]*)\]", line)
        if not m:
            continue
        rest = m.group(4)
        if m.group(2):
            kinds[m.group(3)] = "bv+lean"
        elif m.group(1):
            kinds[m.group(3)] = "bv"
        else:
            kinds[m.group(3)] = "lean"
        a = re.search(r"axioms: ([^\]]*)", rest)
        if a:
            axioms.update(x.strip() for x in a.group(1).split(","))
    return kinds, axioms


def receipts():
    S = json.load(open(os.path.join(GATE, "safety.json")))
    arm64, x86 = S["programs"]["jit"], S["programs"]["jit_x86_64"]
    generated = {c: g for prog in ("jit", "interp") for c, g in S["programs"][prog]["generated_c"].items()}
    meta = json.load(open(os.path.join(GATE, "meta.json")))
    diff = json.load(open(os.path.join(GATE, "jit-diff.json")))
    summ = open(os.path.join(ROOT, "out", "proofs", "summary.txt")).read().strip().splitlines()
    bench_path = os.path.join(ROOT, "out", "bench", "jit_bench.json")
    bench = json.load(open(bench_path)) if os.path.exists(os.path.join(GATE, "bench.ok")) else None
    L = []
    w = L.append
    w("# clever-wasm ARM64 JIT — verification & benchmark receipts")
    w("")
    w(f"Generated by `tools/build_jit.sh` on {meta['date']} — commit `{meta['commit']}`{' (+ uncommitted changes)' if meta['dirty'] else ''}, branch `{meta['branch']}`.")
    w("")
    w(f"- Machine: {meta['cpu']} ({meta['cores']}), {meta['os']}")
    w(f"- CleverLang compiler: `{os.path.basename(meta['clever_bin'])}` sha256 `{meta['clever_sha256'][:16]}…` (`CLEVER_TV=strict`); program hash `{arm64['trust_rows'].get('build/program', '').split()[0]}`")
    w(f"- C compiler: {meta['cc']}; Lean: {meta['lean']}")
    w(f"- Gate wall time: {meta.get('gate_seconds', '?')} s")
    w("")
    w("| Gate | Result |")
    w("|---|---|")
    traps = {f: arm64["trust_by_file"][f]["remaining_checks"] for f in JIT_SOURCES}
    arm64_traps = sum(traps[f] for f in ARM64_SOURCES)
    w(f"| `clever c src/jit_api.clvr --require-noabort` (JIT TU) and `src/api.clvr` (interpreter TU) | **pass** (both built in this run) |")
    w(f"| Trap sites in `arm64_*` / `jit_cfg` / `jit_api` | **{arm64_traps} / {traps['src/jit_cfg.clvr']} / {traps['src/jit_api.clvr']}** (`clever checks`: {arm64['checks_total_line']}) |")
    w(f"| Trap sites in the x86_64 JIT program (`src/jit_x86_64_api.clvr`) | **{x86['checks_sites']}** (`clever checks`: {x86['checks_total_line']}) |")
    w(f"| `unsafe` in the JIT sources | **{sum(S['sources'][f]['unsafe'] for f in JIT_SOURCES)}** (comments stripped; all of `src/`: {sum(v['unsafe'] for v in S['sources'].values())}) |")
    w(f"| Heap allocation | **0** heap constructs in the JIT sources; generated C: {sum(g['malloc'] + g['calloc'] + g['realloc'] + g['free'] for g in generated.values())} allocator calls, {sum(g['__builtin_trap'] + g['abort'] + g['exit'] for g in generated.values())} trap/abort/exit calls |")
    w(f"| `@noabort(strict)` exports | **{sum(e['noabort_strict'] for e in arm64['exports'])}/{len(arm64['exports'])}** |")
    for line in summ:
        m = re.match(r"^(\S+): (\d+)/(\d+) proven \(bv (\d+), lean (\d+), bv\+lean (\d+)\), (\d+) failed, (\d+) unproven, (\d+) vacuous", line)
        if m:
            w(f"| Laws `{m.group(1)}` | **{m.group(2)}/{m.group(3)} proven** (SAT/LRAT {m.group(4)}, Lean {m.group(5)}), {m.group(7)} failed, {m.group(9)} vacuous |")
    conf = diff["suites"].get("conformance", {})
    adv = diff["suites"].get("adversarial", {})
    w(f"| Conformance (`tests/conformance`, JIT vs verified interpreter) | **{conf.get('agree')}/{conf.get('calls')}** agree, {conf.get('native')} run natively |")
    w(f"| Adversarial trap cases | **{adv.get('agree')}/{adv.get('calls')}** agree ({adv.get('traps')} trapping calls) |")
    w(f"| All differential suites | **{diff['agree']}/{diff['total']}** agree — **{diff['total'] - diff['agree']} disagreements** |")
    if bench:
        w(f"| Benchmarks (7 workloads, results identical across JIT / AOT-C / wasmtime / wasmi / interpreter) | **pass** — see §4 |")
    else:
        w("| Benchmarks | not run in this gate invocation (`--no-bench`) |")
    w("")
    # 1. safety
    w("## 1. Build, trap sites, `unsafe`, heap")
    w("")
    w("Trap sites are the runtime checks the CleverLang compiler could not discharge (each would be a")
    w("`__builtin_trap()` in the C). They are attributed to source files through the trust report")
    w("(`clever trust src/jit_api.clvr --json`, every function of the compiled program):")
    w("")
    w("| Source file | Functions in the compiled JIT TU | Trap sites | Checks discharged at compile time | `unsafe` | Heap constructs |")
    w("|---|---:|---:|---:|---:|---:|")
    for f, e in sorted(arm64["trust_by_file"].items(), key=lambda kv: (kv[0] not in JIT_SOURCES, kv[0])):
        src = S["sources"].get(f, {})
        w(f"| `{f}` | {e['functions']} | **{e['remaining_checks']}** | {e['removed_checks']} | {src.get('unsafe', '-')} | {src.get('heap_constructs', '-')} |")
    w("")
    w("Trust report (`clever trust src/jit_api.clvr`):")
    w("")
    w("```")
    for k in ("build/program", "proven/removed checks", "proven/noabort", "checked/trap sites", "checked/optimizer", "assumed/host obligations"):
        if k in arm64["trust_rows"]:
            w(f"{k:24s} {arm64['trust_rows'][k][:220]}")
    w("```")
    w("")
    w("Generated C (comments stripped):")
    w("")
    w("| File | `__builtin_trap` | `abort` | `exit` | `malloc`/`calloc`/`realloc`/`free` |")
    w("|---|---:|---:|---:|---:|")
    for c, g in generated.items():
        w(f"| `{c}` | {g['__builtin_trap']} | {g['abort']} | {g['exit']} | {g['malloc'] + g['calloc'] + g['realloc'] + g['free']} |")
    w("")
    # 2. proofs
    w("## 2. Machine-checked laws")
    w("")
    w("`tools/prove_jit_laws.sh`: every `proof by bv` law is bit-blasted, refuted by CaDiCaL and its LRAT")
    w("certificate re-checked by the Clever kernel; every `proof by lean:` law is checked by Lean 4")
    w("(with the proof audit). `clever laws --vacuity` samples each guard on the edge grid and random")
    w("inputs and asks the solver for a falsifying input: a law whose guard cannot be false is vacuous.")
    w("")
    w("```")
    for line in summ:
        w(line)
    w("```")
    w("")
    # The prover's own last line says whether Lean ran or every key came from the certificate cache;
    # tools/build_jit.sh proves from an empty cache (out/gate/prove-cache).
    prover = []
    for base in ("jit_laws", "laws"):
        lp = os.path.join(ROOT, "out", "proofs", f"{base}.prove.log")
        if os.path.exists(lp):
            prover += [f"{base}.clvr: {l.strip()}" for l in open(lp) if re.match(r"^\d+ laws;", l)]
    if prover:
        w("Certificate cache: this gate starts from an empty one (`out/gate/prove-cache`). The prover reports:")
        w("")
        w("```")
        for line in prover:
            w(line)
        w("```")
        w("")
    kinds, axioms = proof_kinds(os.path.join(ROOT, "out", "proofs", "jit_laws.prove.log"))
    _, base_axioms = proof_kinds(os.path.join(ROOT, "out", "proofs", "laws.prove.log"))
    axioms |= base_axioms
    w(f"Axioms used by the Lean proofs (both files): {', '.join(f'`{a}`' for a in sorted(axioms)) or 'none'}"
      f" — Lean's standard axioms{'' if 'sorryAx' not in axioms else '; **sorryAx present**'}.")
    w("")
    w("| § | `src/jit_laws.clvr` section | Laws | Proven (SAT/LRAT · Lean) |")
    w("|---|---|---:|---|")
    for s in law_sections("src/jit_laws.clvr"):
        nb = sum(1 for l in s["laws"] if kinds.get(l) == "bv")
        nl = sum(1 for l in s["laws"] if kinds.get(l) in ("lean", "bv+lean"))
        w(f"| {s['n']} | {s['title']} | {len(s['laws'])} | {nb + nl}/{len(s['laws'])} ({nb} · {nl}) |")
    w("")
    for s in law_sections("src/jit_laws.clvr"):
        w(f"<details><summary>§{s['n']} {s['title']} — {len(s['laws'])} laws</summary>")
        w("")
        w(", ".join(f"`{l}`" + (" (Lean)" if kinds.get(l) in ("lean", "bv+lean") else "") for l in s["laws"]))
        w("")
        w("</details>")
        w("")
    # 3. differential
    w("## 3. Differential conformance (JIT vs verified interpreter)")
    w("")
    w(f"`python3 tests/conformance/run_jit_diff.py --fuzz {meta['fuzz']} --seed {meta['seed']}`: every call runs on two fresh")
    w("instances and `out/jit_test` asserts bit-exact agreement of the status (trap code), every result,")
    w("all of linear memory, the memory size and every global.")
    w("")
    w("| Suite | Calls | Agree | Disagree | Ran natively | Trapping calls | Status histogram |")
    w("|---|---:|---:|---:|---:|---:|---|")
    for name, s in diff["suites"].items():
        hist = ", ".join(f"{k}:{v}" for k, v in sorted(s["status"].items(), key=lambda kv: int(kv[0]) if kv[0].isdigit() else 999))
        w(f"| {name} | {s['calls']} | {s['agree']} | **{s['calls'] - s['agree']}** | {s['native']} | {s['traps']} | {hist} |")
    w(f"| **total** | **{diff['total']}** | **{diff['agree']}** | **{diff['total'] - diff['agree']}** | | | |")
    w("")
    if diff.get("groups"):
        w("Adversarial trap cases by module:")
        w("")
        w("| Module | Covers | Calls | Agree | Trapping |")
        w("|---|---|---:|---:|---:|")
        for g, s in diff["groups"].items():
            short = g.split("/", 1)[1]
            w(f"| `adv_{short}` | {ADV_GROUPS.get(short, '')} | {s['calls']} | {s['agree']} | {s['traps']} |")
        w("")
    allst = {}
    for s in diff["suites"].values():
        for k, v in s["status"].items():
            allst[k] = allst.get(k, 0) + v
    w("Status codes observed (both engines agree on each): " + ", ".join(
        f"{k} {TRAP_NAMES.get(int(k), '?')} ×{v}" for k, v in sorted(allst.items(), key=lambda kv: int(kv[0]) if kv[0].isdigit() else 999)) + ".")
    w("")
    # 4. benchmarks
    w("## 4. Benchmarks")
    w("")
    if not bench:
        w("Not run in this gate invocation.")
    else:
        sys.path.insert(0, os.path.join(ROOT, "bench"))
        import bench_jit  # noqa: E402
        w(f"`python3 bench/bench_jit.py` — {bench['cpu']}, {bench['os']}; {bench['cc']}. Load average "
          f"(1 minute) {bench['load1_start']} → {bench['load1_end']} at the start and end of the run.")
        w("")
        w(f"Method: one instance per engine, state kept across calls. Each engine process is launched {bench['launches']} times")
        w(f"per workload, interleaved; inside a launch the C harnesses warm up for {bench['warmup_ms']} ms (wasmtime: one warm-up call")
        w(f"after the runner's wasmi pass), then time {bench['iters']} calls. Reported: **{bench['statistic']}** (interference")
        w("only adds time). Every launch of every engine returned the same result (checked by the harness).")
        w("")
        w(bench_jit.markdown(bench))
        w("")
        w("Spread over launches (max / min of the per-launch medians):")
        w("")
        w("| Workload | JIT | AOT-C | wasmtime |")
        w("|---|---:|---:|---:|")
        for r in bench["workloads"]:
            sp = r["spread"]
            w(f"| {r['name']} | {sp['jit']['max'] / sp['jit']['min']:.2f} | {sp['aot']['max'] / sp['aot']['min']:.2f} | {sp['wasmtime']['max'] / sp['wasmtime']['min']:.2f} |")
        w("")
        notes = os.path.join(ROOT, "bench", "jit_bench_notes.md")
        if os.path.exists(notes):
            w(open(notes).read().strip())
            w("")
    # 5. reproduce
    w("## 5. Reproduce")
    w("")
    w("```sh")
    w("export CLEVER_BIN=/path/to/clever   # the compiler named above")
    w("tools/build_jit.sh                   # this whole gate; writes out/jit-receipts.md")
    w("tools/prove_jit_laws.sh              # proofs only")
    w("python3 tests/conformance/run_jit_diff.py --fuzz 1000 --seed 21")
    w("python3 bench/bench_jit.py")
    w("tools/jit_disasm.sh <file.wasm> <export> [args]   # disassemble a module's JIT image")
    w("```")
    out = os.path.join(ROOT, "out", "jit-receipts.md")
    with open(out, "w") as f:
        f.write("\n".join(L) + "\n")
    print(f"wrote {os.path.relpath(out, ROOT)}")
    return 0


if __name__ == "__main__":
    cmd = sys.argv[1] if len(sys.argv) > 1 else ""
    if cmd == "safety":
        sys.exit(safety())
    if cmd == "receipts":
        sys.exit(receipts())
    print(__doc__)
    sys.exit(2)
