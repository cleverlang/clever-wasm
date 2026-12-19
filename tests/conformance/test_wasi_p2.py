#!/usr/bin/env python3
"""Component Model + WASI Preview 2 conformance and JIT/interpreter parity for the `clever-wasm` CLI.

Every case runs a real component binary. component_encoder.py (written from the binary format
specification, independently of src/component_model.clvr) links
  * a freestanding C guest (guests/wasi_p2_guest.c, zig cc) that calls the wasi:* interfaces through
    their canonical core signatures, in the shim / fixup shape wit-component produces, and
  * small WAT modules into composed components that exercise the Canonical ABI: each value makes the
    trip host -> consumer -> provider -> consumer -> host across two linear memories, for every pair
    of string encodings.
When a Rust toolchain with the wasm32-wasip2 target is available, a guest using Rust's standard
library runs too.

As in test_wasi_p1.py every case runs under `--jit` AND `--interp` and must agree bit for bit, really
run natively in the first and not at all in the second, and meet its own expectations; --asan repeats
everything on out/clever-wasm-asan. In addition, if the tools are installed (PATH, or WASM_TOOLS= /
WASMTIME=), `wasm-tools validate` must accept every well-formed and refuse every malformed component,
and wasmtime must print the same output.

usage: test_wasi_p2.py [--bin out/clever-wasm] [--asan] [--json out/wasi_p2.json] [-k NAME] [--require-all]
RUSTC_P2 overrides the Rust compiler command (default: rustc).
"""
import argparse
import hashlib
import json
import os
import random
import shlex
import shutil
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import component_encoder as ce  # noqa: E402
import test_wasi_p1 as p1  # noqa: E402
from component_encoder import CFUNC, CMEM, FUNC, INSTANCE, LATIN1, TYPE, UTF8, UTF16, Component, InstanceType, uleb  # noqa: E402
from test_wasi_p1 import ASAN_ENV, ROOT, ZIG, build_wat, eq  # noqa: E402

CACHE = p1.CACHE = os.path.join(ROOT, "out", "wasi_p2_tests")
GUESTS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "guests")
WASM_TOOLS = os.environ.get("WASM_TOOLS") or shutil.which("wasm-tools")
WASMTIME = os.environ.get("WASMTIME") or shutil.which("wasmtime")
RUSTC = shlex.split(os.environ.get("RUSTC_P2", "rustc"))


def wat(name, src):
    with open(build_wat(name, src), "rb") as f:
        return f.read()


def save(name, data):
    os.makedirs(CACHE, exist_ok=True)
    path = os.path.join(CACHE, f"{name}-{p1._digest(data)}.wasm")
    with open(path, "wb") as f:
        f.write(data)
    return path


def build_guest():
    src = os.path.join(GUESTS, "wasi_p2_guest.c")
    with open(src) as f:
        out = os.path.join(CACHE, f"guest-{p1._digest(f.read())}.core.wasm")
    if not os.path.exists(out):
        if not ZIG:
            raise RuntimeError(f"zig is required to build {os.path.basename(out)}")
        os.makedirs(CACHE, exist_ok=True)
        r = subprocess.run([ZIG, "cc", "--target=wasm32-freestanding", "-O2", "-nostdlib", "-Wall", "-Wextra", "-Werror",
                            "-Wl,--no-entry", "-s", src, "-o", out + ".tmp"], capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError("zig cc failed:\n" + r.stderr)
        os.replace(out + ".tmp", out)
    with open(out, "rb") as f:
        return f.read()


def build_rust():
    """Path of the Rust guest, or None and the reason."""
    src = os.path.join(GUESTS, "wasi_p2_std.rs")
    with open(src) as f:
        out = os.path.join(CACHE, f"rust_std-{p1._digest(f.read())}.wasm")
    if os.path.exists(out):
        return out, None
    if not shutil.which(RUSTC[0]):
        return None, "rustc not found"
    r = subprocess.run([*RUSTC, "--target", "wasm32-wasip2", "-O", src, "-o", out + ".tmp"], capture_output=True, text=True)
    if r.returncode:
        why = [line for line in r.stderr.splitlines() if line.startswith("error")] or ["failed"]
        return None, f"rustc --target wasm32-wasip2: {why[0]}"
    os.replace(out + ".tmp", out)
    return out, None


# --------------------------------------------------------------------------------------------
# Canonical ABI components
# --------------------------------------------------------------------------------------------
LIBC = """
  (memory (export "memory") 1)
  (global $heap (mut i32) (i32.const 1024))
  (global $allocs (export "allocs") (mut i32) (i32.const 0))
  (func $realloc (export "cabi_realloc") (param $old i32) (param $osize i32) (param $align i32) (param $size i32) (result i32)
    (local $p i32)
    (global.set $allocs (i32.add (global.get $allocs) (i32.const 1)))
    (local.set $p (i32.and (i32.add (global.get $heap) (i32.sub (local.get $align) (i32.const 1)))
                           (i32.sub (i32.const 0) (local.get $align))))
    (global.set $heap (i32.add (local.get $p) (local.get $size)))
    (block $ok (loop $grow
      (br_if $ok (i32.le_u (global.get $heap) (i32.mul (memory.size) (i32.const 65536))))
      (if (i32.eq (memory.grow (i32.const 1)) (i32.const -1)) (then unreachable))
      (br $grow)))
    ;; a shrinking or growing reallocation keeps the old bytes
    (memory.copy (local.get $p) (local.get $old)
      (select (local.get $osize) (local.get $size) (i32.lt_u (local.get $osize) (local.get $size))))
    (local.get $p))
"""
PAD = 16  # u8 fields that push a value past 16 flat parameters, so it travels as one pointer


def echo_chain(decls, t, enc_consumer, enc_provider):
    """root { provider { echo }; consumer { imports echo; exports echo } }: `echo: func(v: T, p..: u8) ->
    tuple<T, u8...>` is the identity on a pointer in the provider; the consumer forwards it."""
    params = [("v", t)] + [(f"p{i}", "u8") for i in range(PAD)]
    result = ("tuple", t, *["u8"] * PAD)

    p = Component()
    for n, d in decls:
        p.define(n, d)
    m = p.core_instance(p.core_module(wat("echo_provider", f"(module {LIBC} (func (export \"echo\") (param i32) (result i32) (local.get 0)))")))
    ft = p.func_type(params, result)
    f = p.lift(p.core_alias(m, "echo"), ft, mem=p.core_alias(m, "memory", CMEM), realloc=p.core_alias(m, "cabi_realloc"), enc=enc_provider)
    p.export("echo", FUNC, f)

    c = Component()
    it = InstanceType()
    for n, d in decls:
        it.define(n, d)
    it.func("echo", params, result)
    up = c.import_instance("up", it)
    for n, d in decls:
        c.names[n] = c.alias(up, n, TYPE)
    libc = c.core_instance(c.core_module(wat("echo_libc", f"(module {LIBC})")))
    mem, realloc = c.core_alias(libc, "memory", CMEM), c.core_alias(libc, "cabi_realloc")
    low = c.lower(c.alias(up, "echo", FUNC), mem=mem, realloc=realloc, enc=enc_consumer)
    m = c.core_instance(c.core_module(wat("echo_consumer", """(module
      (import "up" "echo" (func $echo (param i32 i32)))
      (import "libc" "memory" (memory 1))
      (import "libc" "cabi_realloc" (func $realloc (param i32 i32 i32 i32) (result i32)))
      (func (export "echo") (param i32) (result i32) (local $r i32)
        (local.set $r (call $realloc (i32.const 0) (i32.const 0) (i32.const 8) (i32.const 512)))
        (call $echo (local.get 0) (local.get $r))
        (local.get $r)))""")), [("up", c.core_exports([("echo", CFUNC, low)])), ("libc", libc)])
    f = c.lift(c.core_alias(m, "echo"), c.func_type(params, result), mem=mem, realloc=realloc, enc=enc_consumer)
    c.export("echo", FUNC, f)

    root = Component()
    pi = root.instantiate(root.component(p))
    ci = root.instantiate(root.component(c), [("up", INSTANCE, pi)])
    for n, d in decls:
        root.define(n, d)
    root.export("echo", FUNC, root.alias(ci, "echo", FUNC), b"\x01" + uleb(root.func_type(params, result)))
    return root.encode()


SHAPE = ("variant", [("none", None), ("circle", "f32"), ("rect", ("tuple", "f64", "f64")), ("label", "string"), ("id", "u64")])
PERSON = ("record", [("name", "string"), ("age", "u8"), ("tags", ("list", "string")), ("home", ("option", "point")), ("perm", "perms")])
DECLS = [("point", ("record", [("x", "s32"), ("y", "s64")])), ("perms", ("flags", ["read", "write", "exec"])),
         ("color", ("enum", ["red", "green", "blue"])), ("shape", SHAPE), ("person", PERSON)]
WIDE = ("flags", [f"f{i}" for i in range(17)])
BIGENUM = ("enum", [f"e{i}" for i in range(300)])
VALUES = [  # (type, [WAVE values that must come back unchanged])
    ("bool", ["true", "false"]), ("s8", ["-128", "127"]), ("u8", ["255"]), ("s16", ["-32768"]), ("u16", ["65535"]),
    ("s32", ["-2147483648"]), ("u32", ["4294967295"]), ("s64", ["-9223372036854775808"]), ("u64", ["18446744073709551615"]),
    ("f32", ["1.5", "-0", "inf", "nan"]), ("f64", ["0.1", "-inf", "5e-324"]), ("char", ["'a'", "'é'", "'✓'", "'😀'"]),
    (("tuple", "u8", "u64", "u16", ("tuple", "char", "s8")), ["(1, 2, 3, ('x', -4))"]),
    (("list", "u16"), ["[]", "[1, 2, 65535]"]), (("list", ("list", "string")), ['[["a"], [], ["bc", ""]]']),
    (("list", "bool"), ["[true, false, true]"]), (("option", ("option", "u32")), ["none", "some(none)", "some(some(7))"]),
    (("result", "string", "u64"), ['ok("fine")', "err(9)"]), (("result", None, "string"), ["ok", 'err("bad")']), (("result", None, None), ["ok", "err"]),
    ("point", ["{x: -1, y: 99999999999}"]), ("perms", ["{}", "{read, exec}"]), ("color", ["blue"]),
    ("shape", ["%none", "circle(2.5)", "rect((1, 0.25))", 'label("sq")', "id(18446744073709551615)"]),
    (("list", "shape"), ['[%none, rect((1, 2)), label("é"), circle(-0.5)]']),
    ("person", ['{name: "Zoë", age: 41, tags: ["a", "ü", "漢字"], home: some({x: 1, y: -2}), perm: {write}}',
                '{name: "", age: 0, tags: [], home: none, perm: {}}']),
    (("list", "person"), ['[{name: "p", age: 1, tags: [], home: none, perm: {read, write, exec}}, {name: "q", age: 2, tags: ["t"], home: some({x: 0, y: 0}), perm: {}}]']),
]
STRINGS = ["", "ascii only", "latin1: é ü ÿ", "mixed ✓ after ascii", "漢字かな", "😀 astral 𝄞", "é" * 5 + "😀" + "a" * 70, "\x7f" + chr(0x80) + chr(0xFF) + chr(0x100) + chr(0xFFFF)]
ENC = {UTF8: "utf8", UTF16: "utf16", LATIN1: "latin1+utf16"}


def wave_str(s):
    return '"' + "".join("\\u{%x}" % ord(c) if ord(c) < 32 or ord(c) == 127 else "\\" + c if c in '"\\' else c for c in s) + '"'


def leaf(extra, funcs, decls=(), **opts):
    """One component, one core module; funcs: name -> (params, result, {options})"""
    c = Component()
    for n, d in decls:
        c.define(n, d)
    m = c.core_instance(c.core_module(wat("leaf", f"(module {LIBC} {extra})")))
    mem, realloc = c.core_alias(m, "memory", CMEM), c.core_alias(m, "cabi_realloc")
    for n, (params, result, o) in funcs.items():
        kw = dict(mem=mem, realloc=realloc, **opts)
        for k, v in o.items():
            kw[k] = c.core_alias(m, v)
        c.export(n, FUNC, c.lift(c.core_alias(m, n), c.func_type(params, result), **kw))
    return c.encode()


LEAF = """
  (global $posts (mut i32) (i32.const 0))
  (func (export "add") (param i32 i32) (result i32) (i32.add (local.get 0) (local.get 1)))
  (func (export "mixed") (param i64 f32 f64 i32) (result f64)
    (f64.add (f64.add (f64.convert_i64_u (local.get 0)) (f64.promote_f32 (local.get 1))) (f64.add (local.get 2) (f64.convert_i32_s (local.get 3)))))
  (func (export "sum") (param $p i32) (param $n i32) (result i64) (local $s i64)
    (block $done (loop $l
      (br_if $done (i32.eqz (local.get $n)))
      (local.set $s (i64.add (local.get $s) (i64.load32_u (local.get $p))))
      (local.set $p (i32.add (local.get $p) (i32.const 4)))
      (local.set $n (i32.sub (local.get $n) (i32.const 1)))
      (br $l)))
    (local.get $s))
  (func (export "twice") (param $p i32) (param $n i32) (result i32) (local $q i32)
    (local.set $q (call $realloc (i32.const 0) (i32.const 0) (i32.const 1) (i32.mul (local.get $n) (i32.const 2))))
    (memory.copy (local.get $q) (local.get $p) (local.get $n))
    (memory.copy (i32.add (local.get $q) (local.get $n)) (local.get $p) (local.get $n))
    (i32.store (i32.const 16) (local.get $q))
    (i32.store (i32.const 20) (i32.mul (local.get $n) (i32.const 2)))
    (i32.const 16))
  (func (export "twice-post") (param i32) ;; gets the core result back
    (if (i32.ne (local.get 0) (i32.const 16)) (then unreachable)))
  ;; values with dirty upper bits are truncated
  (func (export "dirty-u8") (result i32) (i32.const 0xabcdefff))
  (func (export "dirty-s8") (result i32) (i32.const 0x12345680))
  (func (export "dirty-s16") (result i32) (i32.const 0x7fff8000))
  (func (export "dirty-bool") (result i32) (i32.const 2))
  (func (export "dirty-flags") (result i32) (i32.const 0xfffffffe))
  (func (export "nan") (result f64) (f64.reinterpret_i64 (i64.const 0xfff8dead0000beef)))
  ;; invalid values
  (func (export "bad-char") (result i32) (i32.const 0xd800))
  (func (export "big-char") (result i32) (i32.const 0x110000))
  (func (export "bad-color") (result i32) (i32.const 3))
  (func (export "ret-oob") (result i32) (i32.const 0xfffffff8))
  (func (export "ret-unaligned") (result i32) (i32.const 18))
  (func (export "str-oob") (result i32)
    (i32.store (i32.const 16) (i32.const 65530)) (i32.store (i32.const 20) (i32.const 7)) (i32.const 16))
  (func (export "str-edge") (result i32)
    (i32.store (i32.const 16) (i32.const 65534)) (i32.store (i32.const 20) (i32.const 2)) (i32.store16 (i32.const 65534) (i32.const 0x6b6f)) (i32.const 16))
  (func (export "str-bad") (result i32)
    (i32.store (i32.const 16) (i32.const 32)) (i32.store (i32.const 20) (i32.const 2)) (i32.store16 (i32.const 32) (i32.const 0x80c0)) (i32.const 16))
  (func (export "list-wrap") (result i32) ;; 8 * count overflows 32 bits
    (i32.store (i32.const 16) (i32.const 32)) (i32.store (i32.const 20) (i32.const 0x20000001)) (i32.const 16))
  (func (export "bad-nested") (result i32) ;; list<option<u8>> whose second discriminant is 2
    (i32.store (i32.const 16) (i32.const 32)) (i32.store (i32.const 20) (i32.const 2)) (i32.store (i32.const 32) (i32.const 0x00020001)) (i32.const 16))
"""
LEAF_FUNCS = {
    "add": ([("a", "u32"), ("b", "u32")], "u32", {}), "mixed": ([("a", "u64"), ("b", "f32"), ("c", "f64"), ("d", "s8")], "f64", {}),
    "sum": ([("xs", ("list", "u32"))], "u64", {}), "twice": ([("s", "string")], "string", {"post": "twice-post"}),
    "dirty-u8": ([], "u8", {}), "dirty-s8": ([], "s8", {}), "dirty-s16": ([], "s16", {}), "dirty-bool": ([], "bool", {}),
    "dirty-flags": ([], "perms", {}), "nan": ([], "f64", {}), "bad-char": ([], "char", {}), "big-char": ([], "char", {}), "bad-color": ([], "color", {}),
    "ret-oob": ([], "string", {}), "ret-unaligned": ([], "string", {}), "str-oob": ([], "string", {}), "str-edge": ([], "string", {}), "str-bad": ([], "string", {}),
    "list-wrap": ([], ("list", "u64"), {}), "bad-nested": ([], ("list", ("option", "u8")), {}),
}


def bad_realloc(body):
    """`f: func(s: string)` with a broken allocator"""
    c = Component()
    m = c.core_instance(c.core_module(wat("badrealloc", f"""(module (memory (export "memory") 1)
      (func (export "cabi_realloc") (param i32 i32 i32 i32) (result i32) {body}) (func (export "f") (param i32 i32)))""")))
    c.export("f", FUNC, c.lift(c.core_alias(m, "f"), c.func_type([("s", "string")]), mem=c.core_alias(m, "memory", CMEM), realloc=c.core_alias(m, "cabi_realloc"), enc=UTF16))
    return c.encode()


def resources():
    """provider: resource counter (rep = heap pointer) with constructor, methods, a destructor and a
    live count. consumer: exercises own / borrow handles of that resource and one of its own."""
    p = Component()
    libc = p.core_instance(p.core_module(wat("res_dtor", """(module (global $live (export "live") (mut i32) (i32.const 0))
        (global $sum (export "sum") (mut i32) (i32.const 0))
        (memory (export "memory") 1)
        (func (export "dtor") (param i32)
          (global.set $live (i32.sub (global.get $live) (i32.const 1)))
          (global.set $sum (i32.add (global.get $sum) (i32.load (local.get 0))))
          (i32.store (local.get 0) (i32.const -1))))""")))
    r = p.resource("counter-impl", p.core_alias(libc, "dtor"))
    new, rep, drop = (p.canon_resource(op, r) for op in ("new", "rep", "drop"))
    m = p.core_instance(p.core_module(wat("res_provider", """(module
        (import "r" "new" (func $new (param i32) (result i32)))
        (import "r" "rep" (func $rep (param i32) (result i32)))
        (import "r" "drop" (func $drop (param i32)))
        (import "libc" "live" (global $live (mut i32))) (import "libc" "sum" (global $sum (mut i32)))
        (import "libc" "memory" (memory 1))
        (global $next (mut i32) (i32.const 64))
        (func (export "make") (param i32) (result i32)
          (global.set $live (i32.add (global.get $live) (i32.const 1)))
          (global.set $next (i32.add (global.get $next) (i32.const 8)))
          (i32.store (global.get $next) (local.get 0))
          (call $new (global.get $next)))
        ;; borrow<counter> of one's own resource arrives as the representation
        (func (export "inc") (param i32) (result i32)
          (i32.store (local.get 0) (i32.add (i32.load (local.get 0)) (i32.const 1)))
          (i32.load (local.get 0)))
        (func (export "take") (param i32) (result i32) (local $v i32)
          (local.set $v (i32.load (call $rep (local.get 0))))
          (call $drop (local.get 0))
          (local.get $v))
        (func (export "live") (result i32) (global.get $live))
        (func (export "sum") (result i32) (global.get $sum)))""")),
        [("r", p.core_exports([("new", CFUNC, new), ("rep", CFUNC, rep), ("drop", CFUNC, drop)])), ("libc", libc)])
    p.names["counter"] = p.export("counter", TYPE, r)
    api = {"[constructor]counter": ("make", [("start", "u32")], ("own", "counter")),
           "[method]counter.inc": ("inc", [("self", ("borrow", "counter"))], "u32"),
           "[static]counter.take": ("take", [("c", ("own", "counter"))], "u32"),
           "live": ("live", [], "u32"), "sum": ("sum", [], "u32")}
    for n, (core, params, result) in api.items():
        p.export(n, FUNC, p.lift(p.core_alias(m, core), p.func_type(params, result)))

    c = Component()
    it = InstanceType()
    it.define("counter", "resource")
    for n, (_, params, result) in api.items():
        it.func(n, params, result)
    up = c.import_instance("up", it)
    items = [(core, CFUNC, c.lower(c.alias(up, n, FUNC))) for n, (core, _, _) in api.items()]
    items.append(("drop", CFUNC, c.canon_resource("drop", c.alias(up, "counter", TYPE))))
    own = c.resource("local")
    items += [(f"l{op}", CFUNC, c.canon_resource(op, own)) for op in ("new", "rep", "drop")]
    funcs = {
        "roundtrip": """(local $c i32) (local $d i32)
            (local.set $c (call $make (i32.const 40))) (local.set $d (call $make (i32.const 7)))
            (drop (call $inc (local.get $c))) (drop (call $inc (local.get $c)))
            (if (i32.ne (call $live) (i32.const 2)) (then unreachable))
            (if (i32.ne (call $take (local.get $c)) (i32.const 42)) (then unreachable))
            (if (i32.ne (call $live) (i32.const 1)) (then unreachable))
            (call $drop (local.get $d))
            (if (call $live) (then unreachable))
            (call $sum)""",
        "many": """(local $i i32) (local $first i32)
            (local.set $first (call $make (i32.const 1)))
            (loop $l (drop (call $make (i32.const 1))) (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (i32.const 3000))))
            (local.set $i (local.get $first))
            (loop $l (call $drop (local.get $i)) (br_if $l (i32.le_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (i32.add (local.get $first) (i32.const 3000)))))
            (i32.add (call $live) (call $sum))""",
        "own-local": """(local $h i32) (local $v i32) (local.set $h (call $lnew (i32.const 1234))) (local.set $v (call $lrep (local.get $h)))
            (call $ldrop (local.get $h)) (local.get $v)""",
        "trap-double-drop": "(local $c i32) (local.set $c (call $make (i32.const 1))) (call $drop (local.get $c)) (call $drop (local.get $c)) (i32.const 0)",
        "trap-use-after-move": "(local $c i32) (local.set $c (call $make (i32.const 1))) (drop (call $take (local.get $c))) (call $inc (local.get $c))",
        "trap-wrong-type": "(call $inc (call $lnew (i32.const 1)))",
        "trap-forged": "(call $inc (i32.const 999))",
        "trap-zero": "(call $inc (i32.const 0))",
        "trap-rep-foreign": "(call $lrep (call $make (i32.const 1)))",
    }
    core = """(module
        (import "u" "make" (func $make (param i32) (result i32))) (import "u" "inc" (func $inc (param i32) (result i32)))
        (import "u" "take" (func $take (param i32) (result i32))) (import "u" "live" (func $live (result i32)))
        (import "u" "sum" (func $sum (result i32))) (import "u" "drop" (func $drop (param i32)))
        (import "u" "lnew" (func $lnew (param i32) (result i32))) (import "u" "lrep" (func $lrep (param i32) (result i32)))
        (import "u" "ldrop" (func $ldrop (param i32)))
        """ + "\n".join(f'(func (export "{n}") (result i32) {b})' for n, b in funcs.items()) + ")"
    m = c.core_instance(c.core_module(wat("res_consumer", core)), [("u", c.core_exports(items))])
    for n in funcs:
        c.export(n, FUNC, c.lift(c.core_alias(m, n), c.func_type([], "u32")))
    return compose(p, c, funcs), list(funcs)


def dtor_chain():
    """A linked list of resources: the destructor of each node drops the next one."""
    c = Component()
    shim = c.core_instance(c.core_module(wat("dt_shim", """(module (table (export "t") 1 1 funcref) (type $d (func (param i32)))
        (func (export "dtor") (param i32) (call_indirect (type $d) (local.get 0) (i32.const 0))))""")))
    r = c.resource("node", c.core_alias(shim, "dtor"))
    items = [("new", CFUNC, c.canon_resource("new", r)), ("drop", CFUNC, c.canon_resource("drop", r)), ("t", ce.CTABLE, c.core_alias(shim, "t", ce.CTABLE))]
    m = c.core_instance(c.core_module(wat("dt_main", """(module
        (import "" "new" (func $new (param i32) (result i32))) (import "" "drop" (func $drop (param i32))) (import "" "t" (table 1 funcref))
        (global $n (mut i32) (i32.const 0)) (global $pad (mut i32) (i32.const 0))
        (func $down (param $depth i32) (param $next i32) (result i32)
          (if (result i32) (local.get $depth)
            (then (i32.add (i32.const 1) (call $down (i32.sub (local.get $depth) (i32.const 1)) (local.get $next))))
            (else (call $drop (local.get $next)) (i32.const 0))))
        (func $dtor (param $next i32) ;; the representation is the handle of the next node
          (global.set $n (i32.add (global.get $n) (i32.const 1)))
          (if (local.get $next) (then (drop (call $down (global.get $pad) (local.get $next))))))
        (elem (i32.const 0) $dtor)
        (func (export "chain") (param $len i32) (param $pad i32) (result i32) (local $h i32)
          (global.set $pad (local.get $pad))
          (loop $l (local.set $h (call $new (local.get $h))) (br_if $l (local.tee $len (i32.sub (local.get $len) (i32.const 1)))))
          (call $drop (local.get $h))
          (global.get $n)))""")), [("", c.core_exports(items))])
    c.export("chain", FUNC, c.lift(c.core_alias(m, "chain"), c.func_type([("len", "u32"), ("pad", "u32")], "u32")))
    return c.encode()


def compose(p, c, funcs):
    root = Component()
    pi = root.instantiate(root.component(p))
    ci = root.instantiate(root.component(c), [("up", INSTANCE, pi)])
    for n in funcs:
        root.export(n, FUNC, root.alias(ci, n, FUNC))
    return root.encode()


def borrows():
    """The provider hands a borrow of its resource to a callback component that must drop it."""
    impl = Component()  # takes borrow<thing> of an imported resource type
    it = InstanceType()
    it.define("thing", "resource")
    it.func("make", [], ("own", "thing"))
    up = impl.import_instance("up", it)
    impl.names["thing"] = impl.alias(up, "thing", TYPE)
    d = impl.canon_resource("drop", impl.names["thing"])
    m = impl.core_instance(impl.core_module(wat("borrow_impl", """(module (import "u" "drop" (func $drop (param i32)))
        (func (export "good") (param i32) (call $drop (local.get 0)))
        (func (export "leak") (param i32)))""")), [("u", impl.core_exports([("drop", CFUNC, d)]))])
    ft = impl.func_type([("t", ("borrow", "thing"))])
    for n in ("good", "leak"):
        impl.export(n, FUNC, impl.lift(impl.core_alias(m, n), ft))

    p = Component()
    r = p.resource("thing-impl")
    new = p.canon_resource("new", r)
    m = p.core_instance(p.core_module(wat("borrow_provider", """(module (import "u" "new" (func $new (param i32) (result i32)))
        (func (export "make") (result i32) (call $new (i32.const 5))))""")), [("u", p.core_exports([("new", CFUNC, new)]))])
    p.names["thing"] = p.export("thing", TYPE, r)
    p.export("make", FUNC, p.lift(p.core_alias(m, "make"), p.func_type([], ("own", "thing"))))

    c = Component()
    it = InstanceType()
    it.define("thing", "resource")
    it.func("make", [], ("own", "thing"))
    up = c.import_instance("up", it)
    c.names["thing"] = c.alias(up, "thing", TYPE)
    ft = c.func_type([("t", ("borrow", "thing"))])
    items = [("make", CFUNC, c.lower(c.alias(up, "make", FUNC)))]
    items += [(n, CFUNC, c.lower(c.import_func(n, ft))) for n in ("good", "leak")]
    items.append(("drop", CFUNC, c.canon_resource("drop", c.names["thing"])))
    m = c.core_instance(c.core_module(wat("borrow_consumer", """(module (import "u" "make" (func $make (result i32)))
        (import "u" "good" (func $good (param i32))) (import "u" "leak" (func $leak (param i32))) (import "u" "drop" (func $drop (param i32)))
        (func (export "lend") (result i32) (local $h i32) (local.set $h (call $make)) (call $good (local.get $h)) (call $good (local.get $h))
          (call $drop (local.get $h)) (i32.const 1))
        (func (export "lend-leak") (result i32) (call $leak (call $make)) (i32.const 0)))""")), [("u", c.core_exports(items))])
    for n in ("lend", "lend-leak"):
        c.export(n, FUNC, c.lift(c.core_alias(m, n), c.func_type([], "u32")))

    root = Component()
    pi = root.instantiate(root.component(p))
    ii = root.instantiate(root.component(impl), [("up", INSTANCE, pi)])
    ci = root.instantiate(root.component(c), [("up", INSTANCE, pi)] + [(n, FUNC, root.alias(ii, n, FUNC)) for n in ("good", "leak")])
    for n in ("lend", "lend-leak"):
        root.export(n, FUNC, root.alias(ci, n, FUNC))
    return root.encode()


def reentrance():
    """One component lowers its own export, and calls an import from cabi_realloc / post-return."""
    c = Component()
    a = c.core_instance(c.core_module(wat("re_a", '(module (func (export "id") (param i32) (result i32) (local.get 0)))')))
    ft = c.func_type([("x", "u32")], "u32")
    low = c.lower(c.lift(c.core_alias(a, "id"), ft))
    m = c.core_instance(c.core_module(wat("re_b", """(module (import "" "f" (func $f (param i32) (result i32))) (memory (export "memory") 1)
        (func (export "self") (param i32) (result i32) (call $f (local.get 0)))
        (func (export "plain") (param i32 i32) (result i32) (local.get 1))
        (func (export "one") (result i32) (i32.const 1))
        (func (export "post") (param i32) (drop (call $f (i32.const 0))))
        (func (export "cabi_realloc") (param i32 i32 i32 i32) (result i32) (call $f (i32.const 64))))""")), [("", c.core_exports([("f", CFUNC, low)]))])
    mem, realloc = c.core_alias(m, "memory", CMEM), c.core_alias(m, "cabi_realloc")
    c.export("self", FUNC, c.lift(c.core_alias(m, "self"), ft))
    c.export("realloc", FUNC, c.lift(c.core_alias(m, "plain"), c.func_type([("s", "string")], "u32"), mem=mem, realloc=realloc))
    c.export("post", FUNC, c.lift(c.core_alias(m, "one"), c.func_type([], "u32"), post=c.core_alias(m, "post")))
    return c.encode()


def linking():
    """Core linking: shared memory, tables, mutable globals, funcref segments, start functions and
    order of side effects across four core instances and a nested component with an outer alias."""
    c = Component()
    base = c.core_instance(c.core_module(wat("ln_base", """(module
        (memory (export "mem") 1 4) (table (export "tab") 8 8 funcref) (table 2 funcref) (global (export "g") (mut i32) (i32.const 10)) (global (export "k") i32 (i32.const 3))
        (data (i32.const 0) "\\01\\02\\03\\04") (data $passive "\\09\\08")
        (func $start (i32.store8 (i32.const 3) (i32.const 40))) (start $start)
        (func (export "late") (memory.init $passive (i32.const 8) (i32.const 0) (i32.const 2))))""")))
    mid_w = c.core_module(wat("ln_mid", """(module
        (import "b" "mem" (memory 1)) (import "b" "tab" (table 8 funcref)) (import "b" "g" (global $g (mut i32))) (import "b" "k" (global $k i32))
        (type $t (func (param i32) (result i32)))
        (global $off i32 (global.get $k)) (global $ref funcref (ref.func $sq))
        (func $sq (type $t) (i32.mul (local.get 0) (local.get 0)))
        (func $addg (type $t) (global.set $g (i32.add (global.get $g) (local.get 0))) (global.get $g))
        (elem (global.get $k) $sq $addg)
        (data (global.get $k) "\\05\\06")
        (func (export "ref") (table.set (i32.const 6) (global.get $ref)))
        (func (export "peek") (param i32) (result i32) (i32.load8_u (local.get 0)))
        (func $start (global.set $g (i32.add (global.get $g) (i32.const 1)))) (start $start))"""))
    mid = c.core_instance(mid_w, [("b", base)])
    c.core_instance(mid_w, [("b", base)])  # same module again: segments, start and table slots once more
    top = c.core_instance(c.core_module(wat("ln_top", """(module
        (import "b" "tab" (table 8 funcref)) (import "b" "late" (func $late)) (import "m" "peek" (func $peek (param i32) (result i32))) (import "m" "ref" (func $ref))
        (import "b" "g" (global $g (mut i32)))
        (type $t (func (param i32) (result i32)))
        (func (export "go") (result i64) (local $r i64)
          (call $late) (call $ref)
          (local.set $r (i64.extend_i32_u (call $peek (i32.const 3))))                                          ;; 5 (mid's data after base's start)
          (local.set $r (i64.add (i64.mul (local.get $r) (i64.const 100)) (i64.extend_i32_u (call $peek (i32.const 4)))))  ;; 6
          (local.set $r (i64.add (i64.mul (local.get $r) (i64.const 100)) (i64.extend_i32_u (call $peek (i32.const 8)))))  ;; 9
          (local.set $r (i64.add (i64.mul (local.get $r) (i64.const 100)) (i64.extend_i32_u (call_indirect (type $t) (i32.const 7) (i32.const 3)))))  ;; 49
          (local.set $r (i64.add (i64.mul (local.get $r) (i64.const 100)) (i64.extend_i32_u (call_indirect (type $t) (i32.const 8) (i32.const 4)))))  ;; 10+1+1+8 = 20
          (i64.add (i64.mul (local.get $r) (i64.const 100)) (i64.extend_i32_u (call_indirect (type $t) (i32.const 6) (i32.const 6))))))""")),
        [("b", base), ("m", mid)])  # 36
    go = c.lift(c.core_alias(top, "go"), c.func_type([], "u64"))
    inner = Component()  # re-exports an outer module's instance
    inner.section(6, b"\x01" + b"\x00\x11" + b"\x02" + uleb(1) + uleb(mid_w))
    inner._new("cmodule")
    inner.core_instance(inner.core_module(wat("ln_unused", "(module)")))
    inner.export("f", FUNC, inner.import_func("f", inner.func_type([], "u64")))
    i = c.instantiate(c.component(inner), [("f", FUNC, go)])
    c.export("go", FUNC, c.alias(i, "f", FUNC))
    return c.encode()


def tags():
    """Core section 13: a tag defined by one core instance, imported by another, thrown across a
    call between them, caught by try_table (catch and catch_ref + throw_ref) and, uncaught, a trap."""
    c = Component()
    lib = c.core_instance(c.core_module(wat("tag_lib", """(module
        (tag $e (export "e") (param i32)) (tag $f (param i64))
        (func (export "raise") (param i32) (if (local.get 0) (then (throw $e (local.get 0)))))
        (func (export "raise-local") (throw $f (i64.const 5))))""")))
    top = c.core_instance(c.core_module(wat("tag_top", """(module
        (import "l" "e" (tag $e (param i32))) (import "l" "raise" (func $raise (param i32))) (import "l" "raise-local" (func $other))
        (tag $mine (param i32))
        (func $catch (param i32) (result i32)
          (block $h (result i32)
            (try_table (catch $e $h) (call $raise (local.get 0)))
            (i32.const -1)))
        (func $rethrown (param i32) (result i32) (local $x exnref)
          (block $outer (result i32)
            (try_table (catch $e $outer)
              (local.set $x (block $h (result i32 exnref)
                (try_table (catch_ref $e $h) (call $raise (local.get 0)))
                (return (i32.const -2))))
              (drop)
              (throw_ref (local.get $x)))
            (i32.const -3)))
        (func (export "go") (param $n i32) (result i32) (local $s i32)
          (loop $l
            (local.set $s (i32.add (local.get $s) (call $catch (local.get $n))))
            (local.set $s (i32.add (local.get $s) (call $rethrown (local.get $n))))
            (block $m (result i32) (try_table (catch $mine $m) (throw $mine (i32.const 100))) (i32.const 0))
            (local.set $s (i32.add (local.get $s)))
            (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
          (local.get $s))
        (func (export "escape") (result i32) (call $other) (i32.const 0)))""")), [("l", lib)])
    c.export("go", FUNC, c.lift(c.core_alias(top, "go"), c.func_type([("n", "u32")], "u32")))
    c.export("escape", FUNC, c.lift(c.core_alias(top, "escape"), c.func_type([], "u32")))
    return c.encode()


def tags_native():
    """Imported and exported tags in a module the JIT compiles: tags alone keep code native."""
    c = Component()
    lib = c.core_instance(c.core_module(wat("tagn_lib", '(module (tag (export "e") (param i32 i64)))')))
    top = c.core_instance(c.core_module(wat("tagn_top", """(module (import "l" "e" (tag $e (param i32 i64))) (tag $own)
        (func (export "sum") (param $n i32) (result i32) (local $s i32)
          (loop $l (local.set $s (i32.add (local.get $s) (local.get $n))) (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
          (local.get $s)))""")), [("l", lib)])
    c.export("sum", FUNC, c.lift(c.core_alias(top, "sum"), c.func_type([("n", "u32")], "u32")))
    return c.encode()


def started(trap):
    c = Component()
    m = c.core_instance(c.core_module(wat("st", f"""(module (global $g (mut i32) (i32.const 1))
        (func (export "init") (global.set $g (i32.const 77)) {"unreachable" if trap else ""}) (func (export "get") (result i32) (global.get $g)))""")))
    c.start(c.lift(c.core_alias(m, "init"), c.func_type([])))
    c.export("get", FUNC, c.lift(c.core_alias(m, "get"), c.func_type([], "u32")))
    return c.encode()


# --------------------------------------------------------------------------------------------
# Suite: adds wasm-tools and wasmtime to the checks of test_wasi_p1
# --------------------------------------------------------------------------------------------
class Suite(p1.Suite):
    validated, compared = 0, 0

    def direct(self, name, errors, rc=""):
        ok = not errors
        self.cases.append({"name": name, "ok": ok, "rc": rc})
        print(f"  {'ok  ' if ok else 'FAIL'} {name:<44} rc={rc}", flush=True)
        if not ok:
            self.failures.append(name)
            for e in errors:
                print("       " + str(e).replace("\n", "\n       "))

    def skipped_by_filter(self, name):
        return self.only and not any(o in name for o in self.only)

    def validate(self, path, want=True, features=()):
        if not WASM_TOOLS:
            return []
        self.validated += 1
        r = subprocess.run([WASM_TOOLS, "validate", *(x for f in features for x in ("--features", f)), path], capture_output=True, text=True)
        return [] if (r.returncode == 0) == want else [f"wasm-tools validate: expected {'ok' if want else 'an error'}\n{r.stderr[:1000]}"]

    def component(self, name, path, check=None, peer=None, features=(), **kw):
        """A case whose component must validate. peer: None (no wasmtime run), "" (same command line)
        or a wasmtime --invoke expression; its stdout and success must match."""
        if self.skipped_by_filter(name):
            return
        seen = []

        def both(r):
            seen.append(r)
            bad = self.validate(path, features=features)
            assert not bad, bad[0]
            if check:
                check(r)
            if peer is not None and WASMTIME:
                self.compare(r, path, peer, kw)
        self.case(name, path, both, **kw)

    def compare(self, r, path, peer, kw):
        self.compared += 1
        with tempfile.TemporaryDirectory(prefix="cw-wasi-") as tmp:
            dirs, root = kw["setup"](tmp) if kw.get("setup") else ([], None)
            cmd = [WASMTIME, "run"] + [x for d in dirs for x in ("--dir", d)] + [x for e in kw.get("env", ()) for x in ("--env", e)]
            cmd += ["--invoke", peer, path] if peer else [path, *kw.get("args", ())]
            p = subprocess.run(cmd, input=kw.get("stdin", b""), capture_output=True, timeout=300, cwd=tmp)
            eq(p.stdout, r.out, "wasmtime stdout (as got) vs ours (as expected)")
            eq(p.returncode if p.returncode not in (1, 134) or r.rc != 134 else 134, r.rc, "wasmtime exit status")
            eq(p1.snapshot(root), r.tree, "wasmtime sandbox tree")

    def refuse(self, name, data, msg, valid=None):
        """A component that must be refused before any guest code runs. valid: what wasm-tools says."""
        if self.skipped_by_filter(name):
            return
        path = save("refused", data)
        errors = [] if valid is None else self.validate(path, valid)
        for binary in [self.binary] + ([self.asan_binary] if self.asan_binary else []):
            for mode in ("--jit", "--interp"):
                r = p1.run(binary, mode, path, extra_env=ASAN_ENV)
                if r.rc != 1 or msg not in r.err or r.out:
                    errors.append(f"{os.path.basename(binary)} {mode}: rc={r.rc} out={r.out[:100]!r} err={r.err[:1500]!r}, wanted {msg!r}")
        self.direct(name, errors, 1)

    def invoke(self, name, path, fn, args, want, peer_args=None, peer=True, features=(), **kw):
        """want: printed value, or ("trap", message)"""
        def check(r):
            if isinstance(want, tuple):
                eq(r.rc, 134, "exit")
                assert want[1] in r.err, f"{want[1]!r} not in stderr"
                eq(r.out, b"", "stdout")
            else:
                eq(r.rc, 0, "exit")
                eq(r.out.decode(), want + "\n", "result")
        call = f"{fn}({', '.join(peer_args if peer_args is not None else args)})"
        self.component(name, path, check, peer=call if peer else None, features=features, invoke=fn, args=args, **kw)


def mutation_cases(S, name, data, count, seed):
    """Random corruption: no crash, no hang, no sanitizer report; and whatever still runs agrees
    between the modes."""
    if S.skipped_by_filter(name):
        return
    rng = random.Random(seed)
    errors, codes = [], {}
    binary = S.asan_binary or S.binary
    with tempfile.TemporaryDirectory(prefix="cw-mut-") as tmp:
        for k in range(count):
            b = bytearray(data)
            kind = rng.randrange(4)
            if kind == 0:
                del b[rng.randrange(8, len(b)):]
            elif kind == 1:
                at = rng.randrange(8, len(b))
                del b[at:at + rng.randrange(1, 5)]
            else:
                for _ in range(rng.randrange(1, 4)):
                    b[rng.randrange(8, len(b))] = rng.choice([0, 1, 0x7F, 0x80, 0xFF, rng.randrange(256)])
            path = os.path.join(tmp, "m.wasm")
            with open(path, "wb") as f:
                f.write(b)
            out = []
            for mode in ("--jit", "--interp"):
                try:
                    r = p1.run(binary, mode, path, args=["env"], extra_env=ASAN_ENV)
                except subprocess.TimeoutExpired:
                    errors.append(f"#{k} {mode}: timeout")
                    break
                if r.rc < 0 or r.rc > 134 or "Sanitizer" in r.err or "runtime error" in r.err or "internal error" in r.err:
                    errors.append(f"#{k} {mode}: rc={r.rc} {r.err[:1500]}")
                    save(f"crash-{k}", bytes(b))
                out.append((r.rc, r.out))
            if len(set(out)) > 1:
                errors.append(f"#{k}: modes disagree {out}")
            if out:
                codes[out[0][0]] = codes.get(out[0][0], 0) + 1
    if codes.get(1, 0) < count // 4:
        errors.append(f"vacuous: too few mutants were refused ({codes})")
    S.direct(f"{name} {dict(sorted(codes.items()))}", errors)


ESCAPES = ["../secret.txt", "sub/../../secret.txt", "./../secret.txt", "/etc/passwd", "escape_link/secret.txt", "abs_link/passwd", "escape_file",
           "sub/../sub/../../secret.txt", "..", "../sb", "../../../../../../etc/passwd", "escape_link/sb/input.txt", "//etc/passwd", "sub/up/../secret.txt"]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "out", "clever-wasm"))
    ap.add_argument("--asan", action="store_true", help="also run every case on out/clever-wasm-asan")
    ap.add_argument("--json")
    ap.add_argument("-k", action="append", help="only cases whose name contains this")
    ap.add_argument("--require-all", action="store_true", help="fail when a tool or toolchain is missing instead of skipping")
    a = ap.parse_args()
    asan_bin = a.bin + "-asan" if a.asan else None
    for b in filter(None, (a.bin, asan_bin)):
        if not os.access(b, os.X_OK):
            sys.exit(f"missing {b}: run tools/build_cli.sh{' --asan' if a.asan else ''} first")
    S = Suite(a.bin, asan_bin, a.k)
    t0 = time.time()
    core = build_guest()
    command = ce.command_component(core, wat)
    guest = save("guest", command)
    print(f"== cases (binary {os.path.relpath(a.bin, ROOT)}{', + ASan/UBSan build' if asan_bin else ''}; wasm-tools: {WASM_TOOLS or 'absent'}; wasmtime: {WASMTIME or 'absent'})", flush=True)
    for tool, path in (("wasm-tools", WASM_TOOLS), ("wasmtime", WASMTIME)):
        if not path:
            S.skip(f"cross-checks with {tool}", "not installed")

    def text(want, rc=0, err=None):
        def check(r):
            eq(r.rc, rc, "exit")
            eq(r.out.decode("latin1"), want, "stdout")
            if err is not None:
                eq(r.err, err, "stderr")
        return check
    sandbox = p1.sandbox_setup

    # --- wasi:cli, wasi:io ----------------------------------------------------------------------
    named = os.path.join(CACHE, "guest.wasm")
    shutil.copyfile(guest, named)
    S.component("cli: args, env, stdout, stderr, terminal", named, text(
        "argc=4\narg guest.wasm\narg env\narg beta gamma\narg ünï\nenv FOO=bar\nenv EMPTY=\nenv WITH_EQ=a=b\nterminal=0\n".encode().decode("latin1"), 0, "to stderr"),
        peer="", args=["env", "beta gamma", "ünï"], env=["FOO=bar", "EMPTY=", "WITH_EQ=a=b"])
    for cmd, rc, out in (("exit0", 0, "bye\n"), ("exit1", 1, "bye\n"), ("err", 1, "")):
        S.component(f"cli/run: {cmd}", guest, text(out, rc), peer="", args=[cmd])
    blob = bytes(range(256)) * 300 + b"\nend"
    for cmd, via in (("cat", "blocking-read"), ("splice", "blocking-splice")):
        S.component(f"streams: stdin -> stdout via {via} (75 KiB)", guest, text(blob.decode("latin1") + f"\nclosed=1\ntotal={len(blob)}\nagain=11\n"), peer="", args=[cmd], stdin=blob)
    S.component("streams: empty stdin", guest, text("\nclosed=1\ntotal=0\nagain=11\n"), peer="", args=["cat"])
    S.component("streams: subscribe, skip, zero-length read", guest, text("ready=1\nskipped=3\nskipped=2\nempty=0\n5678\n"), peer="", args=["skip"], stdin=b"0123456789")
    S.component("streams: check-write, write, zeroes, flush", guest, text("abc\0\0\0\0\0\0\npermit=1\nerrors=0\n"), peer="", args=["write"])
    S.component("streams: 1 MiB from grown memory", guest, lambda r: (eq(r.rc, 0), eq(len(r.out), (1 << 20) + 10), eq(r.out[-10:], b"\nerrors=0\n")), peer="", args=["big"])
    S.component("streams: failed write is an error resource", guest, text("write=10\ncode file-too-large\ntext=1\n"), setup=sandbox, args=["fserror"])
    S.component("clocks: timers, poll, wall clock", guest, text("resolution=1\nearly=0\nslept=1\nlate=1\npoll ok=1\nfar=0\nwall=1\nwall-resolution=1\n"), peer="", args=["clocks"])
    S.component("random: secure, insecure, seed", guest, text("len=1048576\nbalanced=1\nu64=1\ninsecure=16\ninsecure-u64=1\nseed=1\nnone=0\n"), peer="", args=["random"])
    S.component("sockets are refused", guest, text("tcp=102\ncwd=0\n"), args=["net"])
    if not S.skipped_by_filter("closed pipe"):
        errors = []
        for b in filter(None, (a.bin, asan_bin)):
            for mode in ("--jit", "--interp"):
                rd, wr = os.pipe()
                p = subprocess.Popen([b, "run", mode, guest, "epipe"], stdout=wr, stderr=subprocess.PIPE, stdin=subprocess.DEVNULL, env={**os.environ, **ASAN_ENV})
                os.close(wr)
                os.read(rd, 4096)
                os.close(rd)
                err = p.communicate(timeout=60)[1]
                if p.returncode != 0 or err != b"closed\n":
                    errors.append(f"{mode}: rc={p.returncode} {err[:300]!r}")
        S.direct("streams: closed pipe is stream-error::closed", errors, 0)

    # --- wasi:filesystem ------------------------------------------------------------------------
    def preopens(tmp):
        specs, root = sandbox(tmp)
        os.makedirs(os.path.join(tmp, "box", "other"))
        return specs + [os.path.join(tmp, "box", "other") + "::other dir"], root
    S.component("filesystem: two preopens", guest, lambda r: (eq(r.rc, 0), eq(r.out.decode().splitlines()[::3], ["dir /sandbox", "dir other dir"])), peer="", setup=preopens, args=["preopens"])
    S.component("filesystem: no preopens", guest, text(""), peer="", args=["preopens"])

    def fs_check(r):
        eq(r.rc, 0, "exit")
        eq(r.out.decode().splitlines(), """written=8|BCxyFGH eof=0|at end: n=0|eof=1|set-size: ok|permit=1|A n=4|y++|stream end=11|advise: ok|sync-data: ok|sync: ok|flags=3|type=6
set-times: ok|stat: ok|  type=6 size=7 mtime=1000000000|same=1|same dir=0|hash=1|mkdir: ok|mkdir again: exist|rename: ok|link: ok|symlink: ok|sub/moved.bin|lstat type=5
stat soft: ok|  type=6 size=7 mtime=1000000000|set-times-at: ok|stat hard: ok|  type=6 size=7 mtime=77|read-directory: ok|  entries=8 dirs=1 links=5 sum=6318
rmdir full: not-empty|unlink link: ok|unlink: ok|unlink dir: is-directory|rmdir file: not-directory|stream of dir: is-directory|read dir: is-directory|rmdir: ok|excl: exist
missing: no-entry|file as dir: not-directory|file/: not-directory|write read-only: bad-descriptor|write stream read-only: bad-descriptor|mkdir below file: not-directory
stat below file: not-directory|ro mkdir: read-only|ro unlink: read-only|ro create: read-only|ro write: read-only""".replace("\n", "|").split("|"), "stdout")
        eq(r.tree.get("sb/hard"), ("F", hashlib.sha256(b"A!\0xy++").hexdigest()), "file contents")
    S.component("filesystem: files, streams, directories, links, times", guest, fs_check, setup=sandbox, args=["fs"])
    S.component("filesystem: 600 descriptors", guest, text("span=199\n"), peer="", setup=sandbox, args=["manyfds"])

    def escape_check(r):
        eq(r.rc, 0, "exit")
        o = r.out.decode()
        for p in ESCAPES:
            assert f"open {p}: not-permitted\n  stat: not-permitted\n  hash: not-permitted\n" in o, f"escape {p}"
        for n in ["create via escape_new", "create ../x", "rename out", "rename in", "link in", "link out", "symlink absolute", "symlink out", "mkdir out", "rmdir out", "unlink out",
                  "unlink via link", "set-times out", "readlink absolute", "readlink via link", "sub/..", "sub/up"]:
            assert f"\n{n}: not-permitted\n" in o, n
        assert "\ninside via link: ok\n" in o, "a link that stays inside must work"
        eq(r.tree.get("secret.txt"), ("F", hashlib.sha256(b"TOPSECRET\n").hexdigest()), "secret untouched")
        eq(sorted(k for k in r.tree if "/" not in k), ["sb", "secret.txt"], "nothing created outside")
        eq(sorted(k for k in r.tree if k.startswith("sb/")), sorted(["sb/" + n for n in ("input.txt", "escape_link", "abs_link", "escape_file", "escape_new", "sub", "sub/up")]), "sandbox")
    S.component("filesystem: sandbox escapes", guest, escape_check, peer="", setup=sandbox, args=["escape"])

    # --- traps in WASI calls ----------------------------------------------------------------------
    for what, msg in {"unreachable": "unreachable", "oob": "out of bounds memory access", "div": "divide by zero", "poll-empty": "at least one pollable",
                      "over-permit": "permit", "flush-4097": "more than 4096", "ptr-oob": "out of bounds", "ptr-wrap": "out of bounds", "len-huge": "too long",
                      "ret-oob": "out of bounds", "ret-unaligned": "unaligned", "list-unaligned": "unaligned", "bad-utf8": "invalid UTF-8", "surrogate-utf8": "invalid UTF-8",
                      "bad-enum": "invalid discriminant", "bad-variant": "invalid discriminant", "handle-zero": "unknown handle", "handle-unknown": "unknown handle",
                      "handle-wrong-type": "wrong type", "double-drop": "unknown handle", "use-after-drop": "unknown handle", "drop-wrong-type": "wrong type",
                      "random-huge": "too large"}.items():
        S.component(f"trap: {what}", guest, lambda r, m=msg: (eq(r.rc, 134, "exit"), eq(r.out, b"", "stdout"), eq(m in r.err, True, m)), peer=None if what == "over-permit" else "", setup=sandbox, args=["trap", what])

    # --- Canonical ABI --------------------------------------------------------------------------
    zeros = ["0"] * PAD
    for ec in ENC:
        for ep in ENC:
            path = save("echo_string", echo_chain([], "string", ec, ep))
            for k, s in enumerate(STRINGS):
                w = wave_str(s)
                S.invoke(f"string #{k} {ENC[ec]} -> {ENC[ep]}", path, "echo", [w] + zeros, f"({', '.join([w] + zeros)})", peer=ord(max(s or "a")) < 127)
    long = "".join(chr(0x20 + i % 90) for i in range(100000)).replace('"', "q").replace("\\", "b") + "é✓😀"
    for ec, ep in ((UTF8, UTF16), (UTF16, LATIN1), (LATIN1, UTF8)):
        S.invoke(f"string 100 KB {ENC[ec]} -> {ENC[ep]}", save("echo_string", echo_chain([], "string", ec, ep)), "echo", [f'"{long}"'] + zeros, f'("{long}", {", ".join(zeros)})', peer=False)
    for k, (t, values) in enumerate(VALUES + [(WIDE, None), (BIGENUM, None)]):
        decls = list(DECLS)
        if values is None:
            n = t[0]
            decls, t, values = [(f"wide-{n}", t)], f"wide-{n}", {"flags": ["{f0, f8, f16}"], "enum": ["e299"]}[n]
        path = save("echo_value", echo_chain(decls, t, *[(UTF8, UTF16), (UTF16, UTF8), (LATIN1, UTF8)][k % 3]))
        for v in values:
            S.invoke(f"value {v[:36]}", path, "echo", [v] + zeros, f"({', '.join([v] + zeros)})", peer=v.isascii() and v not in ("-0", "5e-324") and "none, perm" not in v)  # wasmtime formats those differently
    path = save("leaf", leaf(LEAF, LEAF_FUNCS, DECLS))
    S.invoke("flat: add", path, "add", ["4294967295", "2"], "1")
    S.invoke("flat: i64, f32, f64, s8", path, "mixed", ["4", "0.5", "0.25", "-1"], "3.75")
    S.invoke("flat: sum(list<u32>)", path, "sum", ["[1, 2, 4294967295]"], "4294967298")
    if not S.skipped_by_filter("WAVE"):
        P = save("echo_value", echo_chain(DECLS, "person", UTF8, UTF16))
        S.invoke("WAVE: fields reordered, none omitted", P, "echo", ['{perm: {}, tags: [], age: 7, name: "n\\u{e9}\\n"}'] + zeros,
                 '({name: "né\\n", age: 7, tags: [], home: none, perm: {}}, ' + ", ".join(zeros) + ")", peer=False)
        for k, v in enumerate(['{name: "x"}', '{name: "x", age: 256, tags: [], perm: {}}', '{name: "x", name: "y", age: 1, tags: [], perm: {}}', '{name: "x, age: 1}', "{", "", "[" * 5000]):
            for mode in ("--jit", "--interp"):
                r = p1.run(asan_bin or a.bin, mode, P, invoke="echo", args=[v] + zeros, extra_env=ASAN_ENV)
                S.direct(f"WAVE: bad argument #{k} ({mode})", [] if r.rc == 1 and "bad argument" in r.err else [(r.rc, r.err[:500])], r.rc)
    S.invoke("flat: sum([])", path, "sum", ["[]"], "0")
    S.invoke("post-return sees the core result", path, "twice", ['"abc"'], '"abcabc"')
    S.invoke("bare text for a string argument", path, "twice", ["abc d"], '"abc dabc d"', peer_args=['"abc d"'])
    for fn, want in {"dirty-u8": "255", "dirty-s8": "-128", "dirty-s16": "-32768", "dirty-bool": "true", "dirty-flags": "{write, exec}", "nan": "nan", "str-edge": '"ok"',
                     "bad-char": ("trap", "invalid character"), "big-char": ("trap", "invalid character"), "bad-color": ("trap", "invalid discriminant"),
                     "ret-oob": ("trap", "out of bounds"), "ret-unaligned": ("trap", "unaligned"), "str-oob": ("trap", "out of bounds"), "str-bad": ("trap", "invalid UTF-8"),
                     "list-wrap": ("trap", ""), "bad-nested": ("trap", "invalid discriminant")}.items():
        S.invoke(f"lift: {fn}", path, fn, [], want)
    S.invoke("lift: unpaired surrogate", save("leaf", leaf("""(func (export "f") (result i32) (i32.store (i32.const 16) (i32.const 32)) (i32.store (i32.const 20) (i32.const 1))
        (i32.store16 (i32.const 32) (i32.const 0xd801)) (i32.const 16))""", {"f": ([], "string", {})}, enc=UTF16)), "f", [], ("trap", "surrogate"))
    for what, body, want in (("out of bounds", "(i32.const 65534)", ("trap", "realloc")), ("unaligned", "(i32.const 1)", ("trap", "realloc")), ("wrapping", "(i32.const -2)", ("trap", "realloc")),
                             ("trapping", "unreachable", ("trap", "unreachable"))):
        S.invoke(f"lower: {what} realloc", save("badrealloc", bad_realloc(body)), "f", ['"abcdef"'], want)

    # --- resources, reentrance, linking -----------------------------------------------------------
    data, names = resources()
    path = save("resources", data)
    for fn in names:
        want = {"roundtrip": "49", "many": "3001", "own-local": "1234", "trap-double-drop": ("trap", "unknown handle"), "trap-use-after-move": ("trap", "unknown handle"),
                "trap-wrong-type": ("trap", "wrong type"), "trap-forged": ("trap", "unknown handle"), "trap-zero": ("trap", "unknown handle"), "trap-rep-foreign": ("trap", "wrong type")}[fn]
        S.invoke(f"resource: {fn}", path, fn, [], want)
    path = save("borrows", borrows())
    S.invoke("resource: lend twice, then drop", path, "lend", [], "1")
    S.invoke("resource: borrow kept past the call", path, "lend-leak", [], ("trap", "borrowed handle"))
    path = save("dtor_chain", dtor_chain())
    S.invoke("destructors nested 400 deep", path, "chain", ["400", "0"], "400")
    S.invoke("destructors nested without bound", path, "chain", ["200000", "0"], ("trap", "call stack exhausted"), peer=False)
    S.invoke("destructors nested, 900 frames each", path, "chain", ["100000", "900"], ("trap", "call stack exhausted"), peer=False)
    path = save("reentrance", reentrance())
    S.invoke("a component cannot call itself", path, "self", ["1"], ("trap", "cannot enter"))
    S.invoke("realloc cannot call imports", path, "realloc", ['"x"'], ("trap", "cannot leave"))
    S.invoke("post-return cannot call imports", path, "post", [], ("trap", "cannot leave"), peer=False)  # wasmtime prints the result first
    S.invoke("core linking: memory, table, globals, starts", save("linking", linking()), "go", [], "50609492036")
    path = save("tags", tags())
    S.invoke("core tags: linked tag, catch, catch_ref + throw_ref", path, "go", ["10"], str(sum(2 * n + 100 for n in range(1, 11))),
             expect_native=None)  # catch_ref keeps the merged module interpreted (exnref collector roots)
    S.invoke("core tags: tag sections in a native module", save("tags_native", tags_native()), "sum", ["1000"], "500500")
    S.invoke("core tags: uncaught exception traps", path, "escape", [], ("trap", "exception"), expect_native=None)
    S.invoke("component start function", save("started", started(False)), "get", [], "77", peer=False, features=["cm-values"])  # unsupported by wasmtime
    S.invoke("component start function traps", save("started", started(True)), "get", [], ("trap", "unreachable"), peer=False, features=["cm-values"])

    # --- linking errors and malformed components ----------------------------------------------------
    def root(build):
        c = Component()
        build(c)
        return c.encode()

    def bad_import(iface, build):
        def f(c):
            it = InstanceType()
            build(it)
            c.import_instance(iface, it)
        return root(f)
    S.refuse("link: unknown interface", bad_import("acme:missing/thing@1.0.0", lambda t: None), "unknown import 'acme:missing/thing@1.0.0'", True)
    S.refuse("link: WASI 0.3 is not 0.2", bad_import("wasi:cli/stdout@0.3.0", lambda t: None), "unknown import 'wasi:cli/stdout@0.3.0'", True)
    S.refuse("link: unknown function", bad_import("wasi:random/random@0.2.0", lambda t: t.func("nope", [])), "does not provide 'nope'", True)
    S.refuse("link: wrong function type", bad_import("wasi:random/random@0.2.0", lambda t: t.func("get-random-u64", [], "u32")), "incompatible type", True)
    S.refuse("link: wrong parameter name", bad_import("wasi:random/random@0.2.0", lambda t: t.func("get-random-bytes", [("n", "u64")], ("list", "u8"))), "incompatible type", True)
    S.refuse("link: wrong record field", bad_import("wasi:clocks/wall-clock@0.2.0", lambda t: t.define("datetime", ("record", [("seconds", "u64"), ("nanos", "u32")]))), "incompatible", True)
    S.refuse("link: record where a resource is exported", bad_import("wasi:io/poll@0.2.0", lambda t: t.define("pollable", ("record", [("a", "u8")]))), "incompatible", True)
    S.refuse("no wasi:cli/run export", root(lambda c: None), "does not export wasi:cli/run", True)
    S.refuse("malformed: header only, truncated section", b"\0asm\x0d\0\1\0\x07\x05\x01", "invalid component", False)
    S.refuse("malformed: unknown section", b"\0asm\x0d\0\1\0\x1f\x00", "invalid component", False)
    S.refuse("malformed: bad core module", root(lambda c: c.core_module(b"\0asm\1\0\0\0\x01\x02\x01\x40")), "invalid core module", False)
    S.refuse("malformed: type index out of range", root(lambda c: c.import_(b"f", FUNC, b"\x01\x05")), "invalid component", False)
    S.refuse("malformed: duplicate export", root(lambda c: [c.export("x", FUNC, c.import_func("f", c.func_type([]))), c.export("x", FUNC, 0)]), "invalid component", False)
    S.refuse("malformed: name not kebab-case", root(lambda c: c.import_func("not_kebab", c.func_type([]))), "invalid component", False)
    S.refuse("malformed: name not UTF-8", root(lambda c: c.import_func(b"a\xff", c.func_type([]))), "invalid component", False)

    def lift_without(**kw):
        def f(c):
            m = c.core_instance(c.core_module(wat("nomem", f'(module {LIBC} (func (export "f") (param i32 i32)))')))
            o = {k: c.core_alias(m, "memory", CMEM) if k == "mem" else c.core_alias(m, "cabi_realloc") for k in kw}
            c.lift(c.core_alias(m, "f"), c.func_type([("s", "string")]), **o)
        return root(f)
    S.refuse("canon: string without memory", lift_without(), "`memory` is required", False)
    S.refuse("canon: string without realloc", lift_without(mem=1), "`realloc` is required", False)
    S.refuse("canon: wrong core signature", root(lambda c: c.lift(c.core_alias(c.core_instance(c.core_module(wat("sig", '(module (func (export "f") (param i64)))'))), "f"),
                                                                c.func_type([("x", "u32")]))), "expected i>", False)
    S.refuse("canon: borrow in a result", root(lambda c: [c.resource("r"), c.func_type([], ("borrow", "r"))]), "component", False)
    S.refuse("core link: missing import", root(lambda c: c.core_instance(c.core_module(wat("imp", '(module (import "a" "b" (func)))')))), "missing core instantiation argument 'a'", False)

    def core_mismatch(c):
        x = c.core_instance(c.core_module(wat("exp", '(module (func (export "b") (param i32)))')))
        c.core_instance(c.core_module(wat("imp", '(module (import "a" "b" (func)))')), [("a", x)])
    S.refuse("core link: signature mismatch", root(core_mismatch), "has type i>, expected >", False)
    if not S.skipped_by_filter("module is still"):
        r = p1.run(a.bin, "--jit", save("core", b"\0asm\1\0\0\0"))
        S.direct("a core module is still a WASI P1 module", [] if r.rc == 1 and "'_start' not found" in r.err else [r.err], r.rc)
    mutation_cases(S, "mutants of the command", command, 60, 1)
    mutation_cases(S, "mutants of the resource component", data, 60, 2)

    # --- versions ---------------------------------------------------------------------------------
    for v in ("0.2.3", "0.2.8"):
        S.component(f"interfaces @{v}", save("guest_v", ce.command_component(core, wat, version=v)), text("bye\n", 1), peer="" if v == "0.2.3" else None, args=["exit1"])
    S.component("utf16 canonical strings in WASI calls", save("guest_u16", ce.command_component(wat("u16", """(module
        (import "wasi:cli/environment" "get-arguments" (func $args (param i32)))
        (import "wasi:cli/exit" "exit" (func $exit (param i32)))""" + LIBC + """
        (func (export "run") (result i32) (call $args (i32.const 16))
          ;; argv[1] is "é✓" in UTF-16: two code units
          (i32.ne (i32.const 0x271300e9) (i32.load (i32.load offset=8 (i32.load (i32.const 16)))))))"""), wat, enc=UTF16)), text("", 0), peer="", args=["é✓"])

    # --- real-world toolchain -----------------------------------------------------------------------
    rust, why = build_rust()
    if rust:
        def rust_setup(tmp):
            specs, root_dir = sandbox(tmp)
            return [specs[0].replace("::/sandbox", "::/d")], root_dir

        def rust_check(r):
            eq(r.rc, 7, "exit")
            o = r.out.decode()
            for line in ['env [("A", "1"), ("B", "x=y")] args ["one", "two words"]', 'line "first\\n" rest 4', "hello WORLD+app", "mkdir again: err AlreadyExists",
                         "rmdir full: err DirectoryNotEmpty", "copy: ok 5", "write outside: err PermissionDenied", "slept true", "wall true", "map 328350", "x" * 300000] + \
                        [f"/d/{p}: err PermissionDenied" for p in ("../secret.txt", "escape_link/secret.txt", "abs_link/passwd", "escape_file", "sub/../../secret.txt")]:
                assert line in o, f"missing {line[:80]!r}"
            eq(r.err, "to stderr", "stderr")
        S.component("Rust std on wasm32-wasip2", rust, rust_check, peer="", setup=rust_setup, args=["one", "two words"], env=["A=1", "B=x=y"], stdin=b"first\nrest")
    else:
        S.skip("Rust std on wasm32-wasip2", why)

    total, passed, dt = len(S.cases), sum(1 for c in S.cases if c["ok"]), time.time() - t0
    print(f"== {passed}/{total} passed, {len(S.skipped)} skipped, {dt:.1f}s{' (each case: --jit, --interp' + (', ASan --jit, ASan --interp)' if asan_bin else ')')}"
          f"; {S.validated} wasm-tools validations, {S.compared} wasmtime comparisons")
    if a.json:
        os.makedirs(os.path.dirname(os.path.abspath(a.json)), exist_ok=True)
        with open(a.json, "w") as f:
            json.dump({"passed": passed, "total": total, "skipped": S.skipped, "asan": bool(asan_bin), "wasm_tools": S.validated, "wasmtime": S.compared,
                       "binary": os.path.relpath(a.bin, ROOT), "seconds": round(dt, 1), "cases": S.cases}, f, indent=1)
    sys.exit(0 if total and passed == total and not (a.require_all and S.skipped) else 1)


if __name__ == "__main__":
    main()
