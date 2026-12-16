"""Wasmtime side of tools/wasm_smith_fuzz.py: the batch as one `.wast` script for `wasmtime wast`.

The script holds, for every module, its definition and one block per call: a fresh instance, the call
with the interpreter's outcome as the expectation (results bit for bit except NaN payloads, or the
kind of trap), every comparable exported global, and the size and CRC-32 of memory 0, computed by a
small checker module that imports it. Wasmtime stops at the first directive that fails; the run then
goes on with the next call, so one difference does not hide others.
"""
import re
import struct
import subprocess
import zlib

# Interpreter trap status -> text of the Wasmtime trap. Status 3 has two texts, see `retext`.
TRAPS = {1: "unreachable", 2: "integer divide by zero", 4: "out of bounds memory access", 8: "out of bounds table access",
         9: "uninitialized element", 10: "indirect call type mismatch", 11: "out of bounds table access",
         13: "null reference", 14: "unaligned atomic", 16: "atomic wait on non-shared memory", 18: "null reference",
         19: "cast failure", 27: "out of bounds array access"}
OVERFLOW, CONVERSION = "integer overflow", "invalid conversion to integer"
EXCEPTION = 12
START_TRAPS = {**TRAPS, 3: OVERFLOW, EXCEPTION: "thrown Wasm exception"}
FLAGS = ["-W", "all-proposals=y,shared-memory=y,relaxed-simd-deterministic=y,max-instances=1000000,max-memories=1000000,"
               "max-tables=1000000"]
WIDTH = {"i": 32, "l": 64, "f": 32, "d": 64}
WAT = {"i": "i32", "l": "i64", "f": "f32", "d": "f64", "v": "v128"}


def quote(data):
    return '"' + "".join(chr(b) if 0x20 <= b < 0x7F and b not in b'"\\' else f"\\{b:02x}" for b in data) + '"'


def number(t, bits):
    if t in "il":
        return f"({WAT[t]}.const {bits & ((1 << WIDTH[t]) - 1)})"
    if t == "f":
        x = struct.unpack("<f", struct.pack("<I", bits & 0xFFFFFFFF))[0]
    else:
        x = struct.unpack("<d", struct.pack("<Q", bits))[0]
    if x != x:
        mantissa = bits & (0x7FFFFF if t == "f" else (1 << 52) - 1)
        text = f"{'-' if bits >> (WIDTH[t] - 1) & 1 else ''}nan:0x{mantissa:x}"
    else:
        text = "inf" if x == float("inf") else "-inf" if x == float("-inf") else x.hex()
    return f"({WAT[t]}.const {text})"


def argument(t, slots, heap):
    if t == "v":
        return f"(v128.const i64x2 {slots[0]} {slots[1]})"
    return f"(ref.null {heap})" if t == "r" else number(t, slots[0])


def expectation(t, slots):
    if t == "v":
        return f"(v128.const i64x2 {slots[0]} {slots[1]})"
    if t in "rn":
        return "(ref.null)" if slots[0] == (1 << 64) - 1 else "(either (ref.func) (ref.extern) (ref.any))"
    return number(t, slots[0])


def take(types, slots):
    """Split operand-stack slots by value type; None when the counts disagree."""
    out, at = [], 0
    for t in types:
        n = 2 if t == "v" else 1
        out.append(slots[at:at + n])
        at += n
    return out if at == len(slots) else None


def crc_tables():
    """Slicing-by-8 tables of the zlib CRC-32."""
    base = []
    for c in range(256):
        for _ in range(8):
            c = (c >> 1) ^ (0xEDB88320 if c & 1 else 0)
        base.append(c)
    tables = [base]
    for _ in range(7):
        tables.append([(x >> 8) ^ base[x & 255] for x in tables[-1]])
    return b"".join(struct.pack("<256I", *t) for t in tables)


CRC_TABLES = quote(crc_tables())


def checker(export, memory_type):
    """Module $CHK: the page count and the CRC-32 (eight bytes a step) of memory `export` of instance "I"."""
    i64, shared = memory_type
    a = "i64" if i64 else "i32"
    limits = ("i64 " if i64 else "") + ("0 65536 shared" if shared else "0")
    terms = [f"(i32.load $t offset={1024 * (7 - k)} (i32.shl (i32.and (i32.shr_u (local.get ${'lo' if k < 4 else 'hi'}) "
             f"(i32.const {8 * (k & 3)})) (i32.const 255)) (i32.const 2)))" for k in range(8)]
    xor = terms[0]
    for t in terms[1:]:
        xor = f"(i32.xor {xor} {t})"
    pages = "(memory.size $m)" if i64 else "(i64.extend_i32_u (memory.size $m))"
    return (f"(module definition $CHK (import \"I\" {export} (memory $m {limits})) (memory $t 1) (data (memory $t) (i32.const 0) {CRC_TABLES}) "
            f"(func (export \"crc\") (result i64 i32) (local $p {a}) (local $end {a}) (local $c i32) (local $lo i32) (local $hi i32) "
            f"(local.set $end ({a}.mul (memory.size $m) ({a}.const 65536))) (local.set $c (i32.const -1)) "
            f"(block $done (loop $next (br_if $done ({a}.eq (local.get $p) (local.get $end))) "
            f"(local.set $lo (i32.xor (local.get $c) (i32.load $m (local.get $p)))) (local.set $hi (i32.load $m offset=4 (local.get $p))) "
            f"(local.set $c {xor}) (local.set $p ({a}.add (local.get $p) ({a}.const 8))) (br $next))) "
            f"{pages} (i32.xor (local.get $c) (i32.const -1))))")


def host_module(imports):
    """The `env` functions of tests/fuzz/smith_diff.c (host_fn) and smith_v8.mjs, in WebAssembly."""
    out = []
    for k, (_, name, params, results) in enumerate(imports):
        body = [f"(local.set $acc (i32.const {k + 1}))"]
        for n, t in enumerate(params):
            x = f"(local.get {n})"
            if t in "fd":
                f, i, nan = ("f32", "i32", 0x7FC00000) if t == "f" else ("f64", "i64", 0x7FF8000000000000)
                x = f"(select ({i}.const {nan}) ({i}.reinterpret_{f} {x}) ({f}.ne {x} {x}))"
            body.append(f"(local.set $b {f'(i64.extend_i32_u {x})' if t in 'if' else x})")
            body.append("(local.set $acc (i32.add (i32.mul (local.get $acc) (i32.const 31)) "
                        "(i32.wrap_i64 (i64.xor (local.get $b) (i64.shr_u (local.get $b) (i64.const 32))))))")
        body.append("(if (i32.eq (i32.and (local.get $acc) (i32.const 63)) (i32.const 63)) (then unreachable))")
        for n, t in enumerate(results):
            v = f"(i32.add (local.get $acc) (i32.const {n}))"
            body.append({"i": v, "l": f"(i64.extend_i32_u {v})", "f": f"(f32.convert_i32_u (i32.and {v} (i32.const 65535)))",
                         "d": f"(f64.convert_i32_u (i32.and {v} (i32.const 65535)))"}[t])
        sig = "".join(f" (param {WAT[t]})" for t in params) + "".join(f" (result {WAT[t]})" for t in results)
        out.append(f"(func (export {quote(name.encode())}){sig} (local $acc i32) (local $b i64) {' '.join(body)})")
    return "(module $env " + " ".join(out) + ")"


class Script:
    """Blocks of directives. A block is (module block or None, [(line, what it checks)], call id)."""

    def __init__(self):
        self.blocks = []

    def module(self, ident, path, info, start_status):
        """Add a module; with a `start_status`, only that its instantiation traps this way."""
        lines = []
        if info["imports"]:
            lines += [(host_module(info["imports"]), "harness"), ('(register "env" $env)', "harness")]
        binary = quote(path.read_bytes())
        if start_status:
            lines.append((f"(assert_trap (module binary {binary}) \"{START_TRAPS[start_status]}\")", "start"))
        else:
            lines.append((f"(module definition $M binary {binary})", "definition"))
            # A start function or active segment that Wasmtime runs into a trap shows here.
            lines.append(("(module instance $I $M)", "instantiation"))
            if info["memory"]:
                lines.append((checker(quote(info["memory"][0].encode()), info["memory"][1]), "harness"))
        self.blocks.append((None, lines, ident))
        self.current = self.blocks[-1]

    def call(self, ident, info, export, params, results, raw, heaps, ours, conversion):
        """Add a call with the interpreter's outcome `ours`; False when it cannot be expressed."""
        status = int(ours["si"])
        if "exn" in heaps:  # `wasmtime wast` has no exnref arguments, not even null
            return False
        args = take(params, raw)
        invoke = f"(invoke $I {quote(export)}" + "".join(f" {argument(t, s, h)}" for t, s, h in zip(params, args, heaps)) + ")"
        lines = [("(module instance $I $M)", "harness")]
        if status == 0:
            res = take(results, [int(x, 16) for x in ours["res"].split(",") if x])
            if res is None:
                return False
            lines.append((f"(assert_return {invoke}" + "".join(f" {expectation(t, s)}" for t, s in zip(results, res)) + ")", "results"))
        elif status == EXCEPTION:
            lines.append((f"(assert_exception {invoke})", "trap"))
        elif status == 3:
            lines.append((f"(assert_trap {invoke} \"{CONVERSION if conversion else OVERFLOW}\")", "trap"))
        elif status in TRAPS:
            lines.append((f"(assert_trap {invoke} \"{TRAPS[status]}\")", "trap"))
        else:
            return False
        words = [int(x, 16) for x in ours["globals"].split(",") if x]
        for index, name, t in info["globals"]:
            lines.append((f"(assert_return (get $I {quote(name.encode())}) {number(t, words[index])})", "globals"))
        if info["memory"]:
            lines += [('(register "I" $I)', "harness"), ("(module instance $C $CHK)", "harness"),
                      (f"(assert_return (invoke $C \"crc\") (i64.const {ours['pages']}) (i32.const {int(ours['mem'], 16)}))", "memory")]
        self.blocks.append((self.current, lines, ident))
        return True


def run(exe, script, path, passed, failed, timeout=900):
    """Run the blocks; `passed(ident, lines)` for each that held, `failed(ident, what, line, error)` else."""
    blocks, at = script.blocks, 0
    while at < len(blocks):
        chosen = blocks[at:]
        owner = chosen[0][0]
        if owner is not None:
            chosen = [owner, *chosen]
        text, where = [], []
        for k, (_, lines, _) in enumerate(chosen):
            for line, what in lines:
                text.append(line)
                where.append((k, what))
        path.write_text("\n".join(text) + "\n")
        try:
            p = subprocess.run([exe, "wast", *FLAGS, str(path)], capture_output=True, text=True, errors="replace", timeout=timeout)
            code, err = p.returncode, p.stderr
        except subprocess.TimeoutExpired:
            code, err = "timeout", ""
        skip = 1 if owner is not None else 0
        if code == 0:
            for _, lines, ident in chosen[skip:]:
                passed(ident, lines)
            return
        m = re.search(r"failed directive on .*?\.wast:(\d+)", err)
        if not m:  # a crash or a script error: no directive to blame
            failed(chosen[skip][2], "process", "", f"exit {code}: {err[-1500:]}")
            return
        k, what = where[int(m[1]) - 1]
        line = text[int(m[1]) - 1]
        for _, lines, ident in chosen[skip:k]:
            passed(ident, lines)
        again = retext(line, err) if what in ("trap", "start") else None
        if again:  # status 3 is two traps in Wasmtime: take the other text
            block = chosen[k]
            block[1][[x for x, _ in block[1]].index(line)] = (again, what)
            at += k - skip
            continue
        failed(chosen[k][2], what, line, err)
        at += k - skip + 1
        if chosen[k][0] is None:  # the module itself: none of its calls can run
            while at < len(blocks) and blocks[at][0] is chosen[k]:
                at += 1


def retext(line, err):
    for mine, other in ((OVERFLOW, CONVERSION), (CONVERSION, OVERFLOW)):
        if line.endswith(f'"{mine}")') and f"wasm trap: {other}" in err:
            return line[:-len(mine) - 2] + other + '")'
    return None


def self_test(exe, tmp):
    """Every kind of difference must be reported: a right outcome passes, each wrong one fails. Returns an error or None."""
    wasm = tmp / "self_test.wasm"
    # (memory (export "m") 1) (global (export "g") (mut i32) (i32.const 5)) (func (export "f") (param i32) (result i32)
    #   i32.const 65535 i32.const 7 i32.store8, g = 6, i32.const 8 local.get 0 i32.div_u)
    wasm.write_bytes(bytes.fromhex("0061736d0100000001060160017f017f0302010005030100010606017f0141050b070d03016d020001670300016600000a16"
                                   "01140041ffff0341073a00004106240041082000" "6e0b"))
    data = bytearray(65536)
    info = {"imports": [], "memory": ("m", (False, False)), "globals": [(0, "g", "i")]}
    data[65535] = 7
    right = {"si": "0", "res": "4", "globals": "6", "pages": "1", "mem": f"{zlib.crc32(data):x}"}
    for change, want in (({}, None), ({"res": "5"}, "results"), ({"globals": "5"}, "globals"), ({"mem": "0"}, "memory"),
                         ({"pages": "2"}, "memory"), ({"si": "2"}, "trap"), ({"si": "1", "args": [0]}, "trap"), ({"si": "2", "args": [0]}, None)):
        script, got = Script(), []
        script.module("0", wasm, info, 0)
        script.call("0.0.0", info, b"f", "i", "i", change.get("args", [2]), [None], {**right, **change}, False)
        run(exe, script, tmp / "self_test.wast", lambda *_: None, lambda ident, what, line, err: got.append((what, err)))
        if [w for w, _ in got] != ([want] if want else []):
            return f"self-test {change}: expected {want}, got {got}"
    return None
