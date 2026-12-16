#!/usr/bin/env python3
"""Binary size, cold start, peak RSS and compile / instantiate latency of clever-wasm, Wasmtime and V8.

Process numbers come from the engines' own command lines (node gets the 12-line runner below), started
by a small static C launcher that reads wall time and ru_maxrss from wait4(): the counter behind
`/usr/bin/time -v` and `-l`. A launcher of its own, because Linux carries the parent's high-water
mark across exec and a Python parent would put a floor under every reading. Engines alternate, so load
on the machine hits all of them. Every command is run once first and its output checked.

Compile and instantiate times come from wasm.fyi adapters (adapters/PROTOCOL.md upstream), which time
the engine calls only; each sample is a fresh process.

    tools/footprint.py --wasmtime W --node N --corpora DIR [--before OLD_CLI] [--cpu 3] [--json OUT]
                       [--adapter 'name=command ...' ...]
"""
import argparse
import glob
import json
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import verify_wasm_fyi_25 as probes  # noqa: E402

LAUNCH_C = r"""
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#define RSS_UNIT 1
#else
#define _GNU_SOURCE
#define RSS_UNIT 1024
#endif
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
extern char **environ;
int main(int argc, char **argv) {
    posix_spawn_file_actions_t fa;
    struct timespec a, b;
    struct rusage ru;
    pid_t pid;
    int st;
    (void)argc;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    clock_gettime(CLOCK_MONOTONIC, &a);
    if (posix_spawn(&pid, argv[1], &fa, 0, argv + 1, environ)) return 127;
    wait4(pid, &st, 0, &ru);
    clock_gettime(CLOCK_MONOTONIC, &b);
    printf("%lld %lld %d\n", (b.tv_sec - a.tv_sec) * 1000000000ll + b.tv_nsec - a.tv_nsec,
           (long long)ru.ru_maxrss * RSS_UNIT, WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
    return 0;
}
"""
NODE_JS = r"""'use strict';
const fs = require('fs');
const [file, fn] = process.argv.slice(2);
const m = new WebAssembly.Module(fs.readFileSync(file));
if (fn) {
  const r = new WebAssembly.Instance(m).exports[fn]();
  console.log(String(typeof r === 'bigint' ? r : r >>> 0));
} else if (WebAssembly.Module.imports(m).length) {
  const { WASI } = require('wasi');
  const w = new WASI({ version: 'preview1', args: ['hello.wasm'], returnOnExit: true });
  process.exitCode = w.start(new WebAssembly.Instance(m, w.getImportObject()));
} else new WebAssembly.Instance(m).exports._start();
"""
HELLO = b"hello, world\n"


def hello_p1():
    p = probes
    m = p.Module()
    write = m.import_func("wasi_snapshot_preview1", "fd_write", [p.I32] * 4, [p.I32])
    m.mems = [b"\x00\x01"]
    p.export_mem(m)
    m.datas = [b"\x00" + p.i32(1024) + p.END + p.uleb(len(HELLO)) + HELLO]
    m.func("_start", [], [], p.i32(0), p.i32(1024), p.mem(p.STORE, 2), p.i32(4), p.i32(len(HELLO)), p.mem(p.STORE, 2),
           p.i32(1), p.i32(0), p.i32(1), p.i32(8), p.call(write), p.DROP)
    return m.encode()


def empty():
    m = probes.Module()
    m.func("_start", [], [])
    return m.encode()


def mib(n):
    return f"{n / 2**20:.1f}"


def table(title, head, rows):
    print(f"\n{title}\n\n| " + " | ".join(head) + " |\n|" + " --- |" + " ---: |" * (len(head) - 1))
    for r in rows:
        print("| " + " | ".join(r) + " |")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "out", "clever-wasm"))
    ap.add_argument("--before", help="an older clever-wasm to compare with")
    ap.add_argument("--wasmtime")
    ap.add_argument("--node")
    ap.add_argument("--corpora", help="wasm.fyi corpora directory")
    ap.add_argument("--adapter", action="append", default=[], metavar="NAME=CMD")
    ap.add_argument("--workloads", default="polybench/gemm,text/regex-lite-log-extract,text/wasmparser-module-walk")
    ap.add_argument("--cpu", help="pin everything to this CPU (Linux)")
    ap.add_argument("-n", type=int, default=100, help="launches of a short command (long ones: a fifth)")
    ap.add_argument("--json")
    a = ap.parse_args()
    if a.cpu:
        os.sched_setaffinity(0, {int(c) for c in a.cpu.split(",")})
    tmp = tempfile.mkdtemp(prefix="cwfoot-")
    out = {"host": f"{platform.system().lower()}/{platform.machine()}", "process": {}, "adapter": {}, "size": {}}
    f = lambda n: os.path.join(tmp, n)  # noqa: E731
    with open(f("launch.c"), "w") as h:
        h.write(LAUNCH_C)
    with open(f("run.js"), "w") as h:
        h.write(NODE_JS)
    static = [] if sys.platform == "darwin" else ["-static"]
    subprocess.run([os.environ.get("CC", "cc"), "-O2", *static, f("launch.c"), "-o", f("launch")], check=True)

    engines = {}
    if a.before:
        engines["clever-wasm, before"] = [a.before, "run"]
    engines["clever-wasm"] = [a.bin, "run"]
    engines["clever-wasm --interp"] = [a.bin, "run", "--interp"]
    if a.wasmtime:
        engines["Wasmtime (Cranelift)"] = [a.wasmtime, "run", "-C", "cache=n"]
        engines["Wasmtime (Winch)"] = [a.wasmtime, "run", "-C", "cache=n,compiler=winch"]
    if a.node:
        engines["Node.js (V8)"] = [a.node, f("run.js")]

    # ---- binary size: what a user installs, without symbols ----
    for name, exe in (("clever-wasm, before", a.before), ("clever-wasm", a.bin), ("Wasmtime", a.wasmtime), ("Node.js (V8)", a.node)):
        if not exe:
            continue
        exe = os.path.realpath(shutil.which(exe) or exe)
        s = f("stripped")
        shutil.copy(exe, s)
        os.chmod(s, 0o755)
        subprocess.run(["strip", s], check=False, capture_output=True)
        out["size"][name] = {"as_shipped": os.path.getsize(exe), "stripped": os.path.getsize(s)}
        os.remove(s)

    # ---- whole processes ----
    cases = []  # name, file, export, args, expected stdout, exit code, n
    def add(name, data, args=(), want=b"", fn=None):  # noqa: E306
        path = data
        if isinstance(data, bytes):
            path = f(name.split(" (")[0].replace(" ", "-") + ".wasm")
            with open(path, "wb") as h:
                h.write(data)
        cases.append((name, path, fn, list(args), want, a.n // 5 if fn else a.n))
    add("empty module", empty())
    add("hello, WASI P1", hello_p1(), want=HELLO)
    c_hello = sorted(glob.glob(os.path.join(ROOT, "out", "wasi_p1_tests", "hello-*.wasm")))
    if c_hello:
        add("hello, WASI P1 (C, printf)", c_hello[0])
    p2 = next(p for p in probes.PROBES if p.id == "wasi-p2")
    add("hello, WASI P2 component", p2.files[""], ["one"], probes.HELLO + b"2\none\n")
    if a.corpora:
        by_id = {w["id"]: w for w in json.load(open(os.path.join(a.corpora, "manifest.json")))["workloads"]}
        for w in map(by_id.__getitem__, a.workloads.split(",")):
            add(w["name"], os.path.join(a.corpora, w["wasm"]), want=(str(int(w["expected"][0]) % 2**32) + "\n").encode(), fn=w["export"])
    for name, path, fn, args, want, n in cases:
        cmds = {}
        for e, base in engines.items():
            cmd = base + ((["--invoke", fn] if fn else []) + [path] + args if "Node" not in e else [path] + ([fn] if fn else args))
            if "Node" in e and "component" in name:
                continue
            r = subprocess.run(cmd, capture_output=True, stdin=subprocess.DEVNULL)
            got = r.stdout
            if fn and got.strip().lstrip(b"-").isdigit():
                got = b"%d\n" % (int(got) % 2**32)
            if r.returncode or (want and got != want):
                print(f"skipped: {e}: {name}: exit {r.returncode} {r.stdout[-80:]!r} {r.stderr[-200:]!r}", file=sys.stderr)
                continue
            cmds[e] = [os.path.realpath(shutil.which(cmd[0]))] + cmd[1:]
        got = {e: [] for e in cmds}
        for _ in range(max(5, n)):
            for e, cmd in cmds.items():
                ns, rss, rc = map(int, subprocess.run([f("launch"), *cmd], capture_output=True, check=True).stdout.split())
                assert rc == 0, (e, name, rc)
                got[e].append((ns, rss))
        out["process"][name] = {e: {"wall_ms": statistics.median(x[0] for x in v) / 1e6, "wall_min_ms": min(x[0] for x in v) / 1e6,
                                    "rss": statistics.median(x[1] for x in v), "n": len(v)} for e, v in got.items()}

    # ---- engine calls ----
    for spec in a.adapter if a.corpora else []:
        name, cmd = spec.split("=", 1)
        for w in map(by_id.__getitem__, a.workloads.split(",")):
            req = [{"op": "compile", "path": os.path.abspath(os.path.join(a.corpora, w["wasm"]))},
                   {"op": "instantiate", "module_id": "m1", "imports": "none"},
                   {"op": "call", "instance_id": "i1", "export": w["export"], "args": w["args"], "samples": 1}, {"op": "quit"}]
            rows = []
            for _ in range(15):
                r = subprocess.run(cmd.split(), input="\n".join(map(json.dumps, req)) + "\n", capture_output=True, text=True, check=True)
                r = [json.loads(x) for x in r.stdout.splitlines()]
                assert all(x["ok"] for x in r) and str(r[2]["results"][0]) == str(w["expected"][0]), (name, r)
                rows.append((r[0]["time_ns"], r[1]["time_ns"], r[2]["first_ns"]))
            c, i, first = (statistics.median(x) / 1e6 for x in zip(*rows))
            out["adapter"].setdefault(w["name"], {})[name] = {"compile_ms": c, "instantiate_ms": i, "first_call_ms": first}

    print(f"{out['host']}, load {os.getloadavg()[0]:.1f}")
    table("Binary size (MiB)", ["", "stripped", "as shipped"], [[k, mib(v["stripped"]), mib(v["as_shipped"])] for k, v in out["size"].items()])
    for title, key, fmt in (("Wall time of the whole process, median (ms)", "wall_ms", lambda x: f"{x:.2f}"), ("Peak RSS, median (MiB)", "rss", mib)):
        table(title, [""] + list(engines), [[k] + [fmt(v[e][key]) if e in v else "n/a" for e in engines] for k, v in out["process"].items()])
    if out["adapter"]:
        names = [s.split("=", 1)[0] for s in a.adapter]
        table("Compile / instantiate / first call, median (ms)", [""] + names,
              [[k] + [" / ".join(f"{v[n][m]:.2f}" for m in ("compile_ms", "instantiate_ms", "first_call_ms")) for n in names] for k, v in out["adapter"].items()])
    if a.json:
        with open(a.json, "w") as h:
            json.dump(out, h, indent=1)
    shutil.rmtree(tmp)


if __name__ == "__main__":
    main()
