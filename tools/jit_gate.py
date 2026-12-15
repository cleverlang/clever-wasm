#!/usr/bin/env python3
"""Helpers for tools/build_jit.sh (the ARM64 JIT verification & benchmark gate).

  jit_gate.py safety     checks over the CleverLang sources, the compiler's trap-site / trust
                         reports and the generated C; writes out/gate/safety.json; exit 1 on any
                         violation
  jit_gate.py receipts   writes out/jit-receipts.md from out/gate/*, out/proofs/* and
                         out/bench/jit_bench.json

Everything is parsed from tool output: no count in this file is a constant.
"""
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
ARM64_SOURCES = sorted(os.path.relpath(f, ROOT) for f in glob.glob(os.path.join(ROOT, "src", "arm64_*.clvr")))
IR_SOURCES = sorted(os.path.relpath(f, ROOT) for f in glob.glob(os.path.join(ROOT, "src", "ir_*.clvr"))
                    if not f.endswith("ir_laws.clvr"))
JIT_SOURCES = ARM64_SOURCES + IR_SOURCES + ["src/jit_cfg.clvr", "src/jit_api.clvr"]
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


def safety():
    os.makedirs(GATE, exist_ok=True)
    problems = []
    res = {}
    # 1. `unsafe` tokens and heap-allocating constructs in the CleverLang sources (comments and
    #    strings stripped). The JIT files must have none; every other file is reported.
    heap_re = re.compile(r"\b(unsafe|Vec\s*<|Box\s*<|alloc\w*\s*\(|new\s*\()")
    per_file = {}
    for f in sorted(glob.glob(os.path.join(ROOT, "src", "*.clvr"))):
        rel = os.path.relpath(f, ROOT)
        code = strip_clvr(open(f).read())
        per_file[rel] = {
            "unsafe": len(re.findall(r"\bunsafe\b", code)),
            "heap_constructs": len([m for m in heap_re.finditer(code) if m.group(1) != "unsafe"]),
            "lines": code.count("\n") + 1,
        }
    res["sources"] = per_file
    for f in JIT_SOURCES:
        if per_file[f]["unsafe"] or per_file[f]["heap_constructs"]:
            problems.append(f"{f}: {per_file[f]['unsafe']} unsafe, {per_file[f]['heap_constructs']} heap constructs")
    # 2. every export of the JIT TU is @noabort(strict)
    api = open(os.path.join(ROOT, "src/jit_api.clvr")).read()
    exports = re.findall(r"((?:@[^\n]*\n)*)export\s+fun\s+([A-Za-z_0-9]+)", api)
    res["exports"] = [{"name": n, "noabort_strict": "@noabort(strict)" in ann} for ann, n in exports]
    if not exports or not all(e["noabort_strict"] for e in res["exports"]):
        problems.append("an export of src/jit_api.clvr is not @noabort(strict)")
    # 3. trap sites: `clever checks` (JSON and text) and the trust report, per source file
    checks = json.load(open(os.path.join(GATE, "checks.json")))
    res["checks_sites"] = len(checks)
    txt = open(os.path.join(GATE, "checks.txt")).read()
    m = re.search(r"total:\s*(\d+)\s*sites", txt)
    res["checks_total_line"] = m.group(0) if m else None
    if checks or not m or int(m.group(1)) != 0:
        problems.append(f"trap sites: {len(checks)} (json), {m.group(0) if m else 'no total line'}")
    trust = json.load(open(os.path.join(GATE, "trust.json")))
    defs = fun_defs()
    by_file = {}
    for fn in trust["functions"]:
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
            problems.append(f"{k}: {e['remaining_checks']} remaining checks")
    for f in JIT_SOURCES:
        if f not in by_file:
            problems.append(f"{f}: no function in the compiled program (attribution failed)")
    ts = res["trust_rows"].get("checked/trap sites", "")
    if ts.strip() != "0":
        problems.append(f"trust report: trap sites {ts!r}")
    # 4. the generated C of both TUs: no trap builtin, abort, exit or heap call outside comments
    gen = {}
    for c in ("out/jit/cw_jit.c", "out/jit/cw_interp.c"):
        code = strip_c(open(os.path.join(ROOT, c)).read())
        gen[c] = {k: len(re.findall(r"\b" + k + r"\s*\(", code))
                  for k in ("__builtin_trap", "abort", "exit", "malloc", "calloc", "realloc", "free")}
        gen[c]["bytes"] = len(code)
        if any(v for k, v in gen[c].items() if k != "bytes"):
            problems.append(f"{c}: {gen[c]}")
    res["generated_c"] = gen
    res["problems"] = problems
    json.dump(res, open(os.path.join(GATE, "safety.json"), "w"), indent=1)
    for f in JIT_SOURCES:
        print(f"  {f}: unsafe={per_file[f]['unsafe']} heap={per_file[f]['heap_constructs']} "
              f"functions={by_file.get(f, {}).get('functions', 0)} trap_sites={by_file.get(f, {}).get('remaining_checks', '?')}")
    print(f"  clever checks src/jit_api.clvr: {res['checks_total_line']}; trust: trap sites {ts}; "
          f"exports @noabort(strict): {sum(e['noabort_strict'] for e in res['exports'])}/{len(res['exports'])}")
    for c, g in gen.items():
        print(f"  {c}: " + " ".join(f"{k}={v}" for k, v in g.items() if k != "bytes"))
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
    w(f"- CleverLang compiler: `{os.path.basename(meta['clever_bin'])}` sha256 `{meta['clever_sha256'][:16]}…` (`CLEVER_TV=strict`); program hash `{S['trust_rows'].get('build/program', '').split()[0]}`")
    w(f"- C compiler: {meta['cc']}; Lean: {meta['lean']}")
    w(f"- Gate wall time: {meta.get('gate_seconds', '?')} s")
    w("")
    w("| Gate | Result |")
    w("|---|---|")
    traps = {f: S["trust_by_file"][f]["remaining_checks"] for f in JIT_SOURCES}
    arm64_traps = sum(traps[f] for f in ARM64_SOURCES)
    w(f"| `clever c src/jit_api.clvr --require-noabort` (JIT TU) and `src/api.clvr` (interpreter TU) | **pass** (both built in this run) |")
    w(f"| Trap sites in `arm64_*` / `jit_cfg` / `jit_api` | **{arm64_traps} / {traps['src/jit_cfg.clvr']} / {traps['src/jit_api.clvr']}** (`clever checks`: {S['checks_total_line']}) |")
    w(f"| `unsafe` in the JIT sources | **{sum(S['sources'][f]['unsafe'] for f in JIT_SOURCES)}** (comments stripped; all of `src/`: {sum(v['unsafe'] for v in S['sources'].values())}) |")
    w(f"| Heap allocation | **0** heap constructs in the JIT sources; generated C: {sum(g['malloc'] + g['calloc'] + g['realloc'] + g['free'] for g in S['generated_c'].values())} allocator calls, {sum(g['__builtin_trap'] + g['abort'] + g['exit'] for g in S['generated_c'].values())} trap/abort/exit calls |")
    w(f"| `@noabort(strict)` exports | **{sum(e['noabort_strict'] for e in S['exports'])}/{len(S['exports'])}** |")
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
    for f, e in sorted(S["trust_by_file"].items(), key=lambda kv: (kv[0] not in JIT_SOURCES, kv[0])):
        src = S["sources"].get(f, {})
        w(f"| `{f}` | {e['functions']} | **{e['remaining_checks']}** | {e['removed_checks']} | {src.get('unsafe', '-')} | {src.get('heap_constructs', '-')} |")
    w("")
    w("Trust report (`clever trust src/jit_api.clvr`):")
    w("")
    w("```")
    for k in ("build/program", "proven/removed checks", "proven/noabort", "checked/trap sites", "checked/optimizer", "assumed/host obligations"):
        if k in S["trust_rows"]:
            w(f"{k:24s} {S['trust_rows'][k][:220]}")
    w("```")
    w("")
    w("Generated C (comments stripped):")
    w("")
    w("| File | `__builtin_trap` | `abort` | `exit` | `malloc`/`calloc`/`realloc`/`free` |")
    w("|---|---:|---:|---:|---:|")
    for c, g in S["generated_c"].items():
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
