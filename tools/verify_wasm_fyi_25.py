#!/usr/bin/env python3
"""End-to-end probes of the 25 wasm.fyi features through the real `clever-wasm` binary.

Every probe is a genuine .wasm module or component, assembled here byte by byte (no wabt, binaryen or
wasm-tools needed), run as a child process exactly as a user would run it:

    out/clever-wasm run [--interp] [--dir ..] [--invoke EXPORT] probe.wasm [args...]

and compared on stdout, exit status and, for traps, the trap message. A feature passes only if all of
its checks pass under both the JIT (the default) and `--interp`. A check is either a value that only
the feature's instructions can produce, or a trap / rejection the proposal requires.

The feature ids are those of wasm.fyi's adapters/features-catalog.json, without the two that only
exist inside a JavaScript engine (js-string-builtins, jspi). `native` in the output counts the probe
functions compiled to machine code: what the JIT does not compile runs in the verified interpreter
inside the same process, and this column shows where that happens.

  python3 tools/verify_wasm_fyi_25.py [--bin out/clever-wasm] [-k FEATURE] [--json OUT] [-v]
                                      [--wasmtime PATH] [--node PATH]   cross-check the expectations
                                      [--emit DIR]                      only write the .wasm files

--wasmtime / --node run the same files in another engine, to show that the modules are valid and the
expected values are not clever-wasm's own opinion. Exit status: 0 iff every selected feature passes
(and no cross-check disagrees).
"""
import argparse
import json
import os
import platform
import re
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.join(ROOT, "tests", "conformance"))
from component_encoder import (CFUNC, CGLOBAL, CMEM, FUNC, INSTANCE, UTF8, UTF16, Component,  # noqa: E402
                               InstanceType, WasiImports, name, sleb, uleb, vec)

# ------------------------------------------------------------------------------------------------
# A small assembler
# ------------------------------------------------------------------------------------------------
I32, I64, F32, F64, V128 = b"\x7f", b"\x7e", b"\x7d", b"\x7c", b"\x7b"
FUNCREF, EXTERNREF, EXNREF, I31REF, ANYREF = b"\x70", b"\x6f", b"\x69", b"\x6c", b"\x6e"
VOID = b"\x40"


def ref(t):
    return b"\x64" + sleb(t)


def refnull(t):
    return b"\x63" + sleb(t)


def fn(params=(), results=()):
    return b"\x60" + vec(list(params)) + vec(list(results))


def op(code, *imms):
    return bytes([code]) + b"".join(uleb(i) for i in imms)


def pre(prefix, code, *imms):
    return bytes([prefix]) + uleb(code) + b"".join(i if isinstance(i, bytes) else uleb(i) for i in imms)


def i32(n):
    return b"\x41" + sleb(n)


def i64(n):
    return b"\x42" + sleb(n)


def f32(x):
    return b"\x43" + struct.pack("<f", x)


def f64(x):
    return b"\x44" + struct.pack("<d", x)


def v128(*lanes):
    """four i32 lanes"""
    return pre(0xFD, 12, struct.pack("<4I", *[x & 0xFFFFFFFF for x in lanes]))


def get(i):
    return op(0x20, i)


def set_(i):
    return op(0x21, i)


def tee(i):
    return op(0x22, i)


def gget(i):
    return op(0x23, i)


def gset(i):
    return op(0x24, i)


def call(i):
    return op(0x10, i)


def br(i):
    return op(0x0C, i)


def br_if(i):
    return op(0x0D, i)


def block(t, *body):
    return b"\x02" + t + b"".join(body) + END


def loop(t, *body):
    return b"\x03" + t + b"".join(body) + END


def if_(t, then, els=None):
    return b"\x04" + t + then + (b"" if els is None else b"\x05" + els) + END


def mem(code, align, off=0, memidx=None):
    if memidx is None:
        return bytes([code]) + uleb(align) + uleb(off)
    return bytes([code]) + uleb(align | 0x40) + uleb(memidx) + uleb(off)


END, DROP, RETURN, UNREACHABLE = b"\x0b", b"\x1a", b"\x0f", b"\x00"
ADD, SUB, MUL, DIV_S, EQZ = b"\x6a", b"\x6b", b"\x6c", b"\x6d", b"\x45"
ADD64, SUB64, MUL64, EQZ64 = b"\x7c", b"\x7d", b"\x7e", b"\x50"
LOAD, LOAD8U, STORE, STORE8 = 0x28, 0x2D, 0x36, 0x3A


class Module:
    """Types are given in order; a recursion group of n types is followed by n - 1 empty placeholders."""

    def __init__(self, *types):
        self.types = list(types)
        self.imports, self.funcs, self.tables, self.mems, self.tags = [], [], [], [], []
        self.globals, self.exports, self.elems, self.datas, self.hints = [], [], [], [], []
        self.nimported = 0

    def type(self, params=(), results=()):
        t = fn(params, results)
        if t not in self.types:
            self.types.append(t)
        return self.types.index(t)

    def import_func(self, mod, field, params, results):
        self.imports.append(name(mod) + name(field) + b"\x00" + uleb(self.type(params, results)))
        self.nimported += 1
        return self.nimported - 1

    def func(self, export, params, results, *body, locals=(), type=None, hints=()):
        """hints: [(offset of the branch instruction within the body expression, 0 | 1)]"""
        ti = self.type(params, results) if type is None else type
        decl = vec([b"\x01" + t for t in locals])
        self.funcs.append((ti, decl, b"".join(body) + END))
        idx = self.nimported + len(self.funcs) - 1
        if hints:
            self.hints.append((idx, [(len(decl) + o, h) for o, h in hints]))
        if export:
            self.exports.append(name(export) + b"\x00" + uleb(idx))
        return idx

    def encode(self):
        out = bytearray(b"\0asm\1\0\0\0")

        def sec(sid, items):
            if items:
                body = vec(items)
                out.extend(bytes([sid]) + uleb(len(body)) + body)
        sec(1, [t for t in self.types if t])
        sec(2, self.imports)
        sec(3, [uleb(t) for t, _, _ in self.funcs])
        sec(4, self.tables)
        sec(5, self.mems)
        sec(13, [b"\x00" + uleb(t) for t in self.tags])
        sec(6, self.globals)
        sec(7, self.exports)
        sec(9, self.elems)
        if self.datas:
            out.extend(b"\x0c" + uleb(len(uleb(len(self.datas)))) + uleb(len(self.datas)))
        if self.hints:
            body = name("metadata.code.branch_hint") + vec(
                [uleb(f) + vec([uleb(o) + b"\x01" + bytes([h]) for o, h in hs]) for f, hs in self.hints])
            out.extend(b"\x00" + uleb(len(body)) + body)
        sec(10, [uleb(len(d + b)) + d + b for _, d, b in self.funcs])
        sec(11, self.datas)
        return bytes(out)


def export_mem(m, n="memory", idx=0):
    m.exports.append(name(n) + b"\x02" + uleb(idx))


def fd_write(m):
    """imports fd_write and returns code that prints the `n` bytes at address `a`"""
    f = m.import_func("wasi_snapshot_preview1", "fd_write", [I32] * 4, [I32])
    return lambda a, n: i32(0) + i32(a) + mem(STORE, 2) + i32(4) + i32(n) + mem(STORE, 2) + i32(1) + i32(0) + i32(1) + i32(8) + call(f) + if_(VOID, UNREACHABLE)


# ------------------------------------------------------------------------------------------------
# Checks and probes
# ------------------------------------------------------------------------------------------------
class Check:
    """One invocation. `out`: exact stdout (bytes, or a list of result lines). `err`: substring of stderr.
    `js=False`: not expressible through the JavaScript API."""

    def __init__(self, what, export, args=(), out=(), rc=0, err=None, flags=(), stdin=b"", file=None, js=True):
        self.what, self.export, self.args = what, export, [str(a) for a in args]
        self.out = out if isinstance(out, bytes) else "".join(f"{v}\n" for v in out).encode()
        self.rc, self.err, self.flags, self.stdin, self.file, self.js = rc, err, list(flags), stdin, file, js


class Probe:
    def __init__(self, fid, title, files, checks, wasmtime=None, node=None, files_dir=None):
        self.id, self.title = fid, title
        self.files = files if isinstance(files, dict) else {"": files}
        self.checks, self.wasmtime, self.node, self.files_dir = checks, wasmtime, node, files_dir


TRAP = 134
PROBES = []


def probe(fid, title, **kw):
    def deco(f):
        files, checks = f()
        PROBES.append(Probe(fid, title, files, checks, **kw))
        return f
    return deco


def trap(what, export, err, args=(), **kw):
    return Check(what, export, args, b"", TRAP, err, **kw)


@probe("mvp", "recursion, loops, memory, call_indirect, traps")
def _():
    m = Module()
    m.mems = [b"\x00\x01"]
    m.datas = [b"\x00" + i32(16) + END + vec([bytes([b]) for b in b"\x01\x02\x03\x04"])]
    fac = m.nimported + len(m.funcs)
    m.func("fac", [I64], [I64], get(0), EQZ64, if_(I64, i64(1), get(0) + get(0) + i64(1) + SUB64 + call(fac) + MUL64))
    # sum of i*i, stored through memory on every iteration
    m.func("sumsq", [I32], [I32],
           block(VOID, loop(VOID, get(0), EQZ, br_if(1),
                            i32(64), i32(64), mem(LOAD, 2), get(0), get(0), MUL, ADD, mem(STORE, 2),
                            get(0), i32(1), SUB, set_(0), br(0))), i32(64), mem(LOAD, 2))
    m.func("data", [], [I32], i32(16), mem(LOAD, 2))
    m.func("div", [I32, I32], [I32], get(0), get(1), DIV_S)
    m.func("hyp", [F64, F64], [F64], get(0), get(0), b"\xa2", get(1), get(1), b"\xa2", b"\xa0", b"\x9f")
    a = m.func(None, [I32], [I32], get(0), i32(7), ADD)
    b = m.func(None, [I32], [I32], get(0), i32(7), MUL)
    m.func("ind", [I32, I32], [I32], get(1), get(0), b"\x11" + uleb(m.type([I32], [I32])) + b"\x00")
    m.tables = [FUNCREF + b"\x00\x02"]
    m.elems = [b"\x00" + i32(0) + END + vec([uleb(a), uleb(b)])]
    m.func("oob", [], [I32], i32(-4), mem(LOAD, 2))
    return m.encode(), [
        Check("fac(20)", "fac", [20], [2432902008176640000]),
        Check("sum of squares through memory", "sumsq", [1000], [333833500]),
        Check("active data segment", "data", [], [0x04030201]),
        Check("f64 sqrt(3*3+4*4)", "hyp", [3, 4], [5]),
        Check("call_indirect [0]", "ind", [0, 5], [12]), Check("call_indirect [1]", "ind", [1, 5], [35]),
        trap("division by zero", "div", "divide by zero", [1, 0]),
        trap("INT_MIN / -1", "div", "integer overflow", [-2147483648, -1]),
        trap("load out of bounds", "oob", "out of bounds memory access"),
        trap("call_indirect out of bounds", "ind", "undefined element", [2, 5])]


@probe("mutable-globals", "mutable global exported by one module, imported by another")
def _():
    owner = Module()
    owner.globals = [I32 + b"\x01" + i32(40) + END]
    owner.exports = [name("counter") + b"\x03\x00"]
    owner.func("read", [], [I32], gget(0))
    owner.func("bump", [], [I32], gget(0), i32(1), ADD, gset(0), gget(0))
    user = Module()
    user.imports = [name("env") + name("counter") + b"\x03" + I32 + b"\x01"]
    user.func("add", [I32], [], gget(0), get(0), ADD, gset(0))
    third = Module()  # the write by `user` must be seen by `owner`
    add = third.import_func("user", "add", [I32], [])
    read = third.import_func("owner", "read", [], [I32])
    third.func("go", [I32], [I32], get(0), call(add), call(read))
    c = Component()
    o = c.core_instance(c.core_module(owner.encode()))
    env = c.core_exports([("counter", CGLOBAL, c.core_alias(o, "counter", CGLOBAL))])
    u = c.core_instance(c.core_module(user.encode()), [("env", env)])
    t = c.core_instance(c.core_module(third.encode()), [("user", u), ("owner", o)])
    c.export("go", FUNC, c.lift(c.core_alias(t, "go"), c.func_type([("n", "s32")], "s32")))
    return {"": owner.encode(), "linked": c.encode()}, [
        Check("exported mutable global", "bump", [], [41]),
        Check("imported mutable global shares the cell", "go", [2], [42], file="linked"),
        Check("imported mutable global, negative", "go", [-41], [-1], file="linked")]


@probe("sign-extension", "i32/i64.extend{8,16,32}_s")
def _():
    m = Module()
    m.func("e8", [I32], [I32], get(0), b"\xc0")
    m.func("e16", [I32], [I32], get(0), b"\xc1")
    m.func("l8", [I64], [I64], get(0), b"\xc2")
    m.func("l16", [I64], [I64], get(0), b"\xc3")
    m.func("l32", [I64], [I64], get(0), b"\xc4")
    return m.encode(), [
        Check("i32.extend8_s", "e8", [0x1234580], [-128]), Check("i32.extend8_s positive", "e8", [0xF7F], [127]),
        Check("i32.extend16_s", "e16", [0x18000], [-32768]), Check("i64.extend8_s", "l8", [0x1FF], [-1]),
        Check("i64.extend16_s", "l16", [0x18001], [-32767]),
        Check("i64.extend32_s", "l32", [0x180000000], [-2147483648])]


@probe("saturating-float-to-int", "all eight *.trunc_sat_* instructions")
def _():
    m = Module()
    for k, (n, src, dst) in enumerate([("i32_f32_s", F32, I32), ("i32_f32_u", F32, I32), ("i32_f64_s", F64, I32), ("i32_f64_u", F64, I32),
                                       ("i64_f32_s", F32, I64), ("i64_f32_u", F32, I64), ("i64_f64_s", F64, I64), ("i64_f64_u", F64, I64)]):
        m.func(n, [src], [dst], get(0), pre(0xFC, k))
    m.func("trapping", [F64], [I32], get(0), b"\xaa")
    return m.encode(), [
        Check("i32.trunc_sat_f32_s(1e10)", "i32_f32_s", ["1e10"], [2147483647]), Check("i32.trunc_sat_f32_u(-5)", "i32_f32_u", ["-5"], [0]),
        Check("i32.trunc_sat_f64_s(nan)", "i32_f64_s", ["nan"], [0]), Check("i32.trunc_sat_f64_u(1e10)", "i32_f64_u", ["1e10"], [-1]),
        Check("i64.trunc_sat_f32_s(-inf)", "i64_f32_s", ["-inf"], [-(1 << 63)]), Check("i64.trunc_sat_f32_u(inf)", "i64_f32_u", ["inf"], [-1]),
        Check("i64.trunc_sat_f64_s(1e300)", "i64_f64_s", ["1e300"], [(1 << 63) - 1]), Check("i64.trunc_sat_f64_u(3.9)", "i64_f64_u", ["3.9"], [3]),
        trap("i32.trunc_f64_s(1e10) still traps", "trapping", "integer overflow", ["1e10"])]


@probe("multi-value", "multiple results, block parameters")
def _():
    m = Module()
    swap = m.func("swap", [I32, I64], [I64, I32], get(1), get(0))
    m.func("three", [], [I32, I64, F64], i32(1), i64(-2), f64(2.5))
    two = m.type([I32, I32], [I32, I32])
    m.func("fib", [I32], [I32], i32(0), i32(1),  # (a, b) travel on the stack as loop parameters
           loop(uleb(two), set_(2), set_(1), get(2), get(1), get(2), ADD, get(0), i32(1), SUB, tee(0), br_if(0)),
           DROP, locals=[I32, I32])
    m.func("swapped", [], [I32], i32(5), i64(9), call(swap), set_(0), b"\xa7", i32(10), MUL, get(0), ADD, locals=[I32])
    return m.encode(), [
        Check("three results", "three", [], [1, -2, 2.5]), Check("swap", "swap", [7, 8], [8, 7]),
        Check("loop with parameters: fib(30)", "fib", [30], [832040]), Check("multi-value call", "swapped", [], [95])]


@probe("bulk-memory", "memory.{init,copy,fill}, data.drop, table.{init,copy}, elem.drop")
def _():
    m = Module()
    m.mems = [b"\x00\x01"]
    m.tables = [FUNCREF + b"\x00\x04"]
    m.datas = [b"\x01" + vec([bytes([b]) for b in b"ABCDEFGH"])]
    dump = m.func(None, [], [I32], i32(0), mem(LOAD, 2))
    m.func("init", [], [I32], i32(0), i32(2), i32(4), pre(0xFC, 8, 0, 0), call(dump))
    m.func("copy", [], [I32], i32(8), i32(0), i32(8), pre(0xFC, 8, 0, 0), i32(0), i32(9), i32(4), pre(0xFC, 10, 0, 0), call(dump))
    m.func("overlap", [], [I32], i32(0), i32(0), i32(8), pre(0xFC, 8, 0, 0), i32(1), i32(0), i32(7), pre(0xFC, 10, 0, 0), i32(4), mem(LOAD, 2))
    m.func("fill", [], [I32], i32(1), i32(0xAB), i32(2), pre(0xFC, 11, 0), call(dump))
    m.func("dropped", [], [], pre(0xFC, 9, 0), i32(0), i32(0), i32(1), pre(0xFC, 8, 0, 0))
    m.func("fill_oob", [], [], i32(65535), i32(0), i32(2), pre(0xFC, 11, 0))
    a = m.func(None, [], [I32], i32(11))
    b = m.func(None, [], [I32], i32(22))
    m.elems = [b"\x01\x00" + vec([uleb(a), uleb(b)])]
    ci = b"\x11" + uleb(m.type([], [I32])) + b"\x00"
    m.func("table", [], [I32], i32(0), i32(0), i32(2), pre(0xFC, 12, 0, 0), i32(2), i32(0), i32(2), pre(0xFC, 14, 0, 0), pre(0xFC, 13, 0),
           i32(2), ci, i32(100), MUL, i32(3), ci, ADD)
    le = lambda s: struct.unpack("<i", s)[0]  # noqa: E731
    return m.encode(), [
        Check("memory.init", "init", [], [le(b"CDEF")]), Check("memory.copy", "copy", [], [le(b"BCDE")]),
        Check("overlapping memory.copy", "overlap", [], [le(b"DEFG")]), Check("memory.fill", "fill", [], [le(b"\0\xab\xab\0")]),
        Check("table.init, table.copy, elem.drop", "table", [], [1122]),
        trap("memory.init after data.drop", "dropped", "out of bounds memory access"),
        trap("memory.fill out of bounds", "fill_oob", "out of bounds memory access")]


@probe("reference-types", "externref/funcref tables, table.{get,set,grow,size,fill}, two tables")
def _():
    m = Module()
    m.tables = [FUNCREF + b"\x00\x02", EXTERNREF + b"\x01\x01\x10"]
    nine = m.func(None, [], [I32], i32(99))
    m.elems = [b"\x03\x00" + vec([uleb(nine)])]  # declarative: allows ref.func
    ci = b"\x11" + uleb(m.type([], [I32]))
    m.func("reffunc", [], [I32], i32(1), b"\xd2" + uleb(nine), op(0x26, 0), i32(1), ci + b"\x00")
    m.func("isnull", [], [I32], i32(0), op(0x25, 1), b"\xd1", b"\xd2" + uleb(nine), b"\xd1", i32(10), MUL, ADD)
    m.func("grow", [], [I32], b"\xd0" + EXTERNREF, i32(5), pre(0xFC, 15, 1), i32(100), MUL, pre(0xFC, 16, 1), ADD)
    m.func("growfail", [], [I32], b"\xd0" + EXTERNREF, i32(16), pre(0xFC, 15, 1))
    m.func("fill", [], [I32], i32(0), b"\xd2" + uleb(nine), i32(2), pre(0xFC, 17, 0), i32(0), ci + b"\x00", i32(1), ci + b"\x00", ADD)
    m.func("select", [I32], [I32], b"\xd0" + FUNCREF, b"\xd2" + uleb(nine), get(0), b"\x1c\x01" + FUNCREF, b"\xd1")
    m.func("oob", [], [I32], i32(7), op(0x25, 1), b"\xd1")
    m.func("null", [], [I32], i32(0), ci + b"\x00")
    return m.encode(), [
        Check("table.set(ref.func) + call_indirect", "reffunc", [], [99]), Check("ref.is_null", "isnull", [], [1]),
        Check("table.grow / table.size on table 1", "grow", [], [106]), Check("table.grow beyond max", "growfail", [], [-1]),
        Check("table.fill", "fill", [], [198]), Check("typed select", "select", [1], [1]), Check("typed select, other arm", "select", [0], [0]),
        trap("table.get out of bounds", "oob", "out of bounds table access"), trap("call through a null entry", "null", "uninitialized element")]


@probe("simd", "v128 memory, arithmetic, shuffle, lanes, v128 result")
def _():
    m = Module()
    m.mems = [b"\x00\x01"]
    lane = lambda k: pre(0xFD, 27, bytes([k]))  # noqa: E731
    m.func("dot", [], [I32], v128(0x00020001, 0x00040003, 0x00060005, 0x00080007), v128(0x00010001, 0x00010001, 0x00010001, 0xFFFF0001),
           pre(0xFD, 186), tee(0), lane(0), get(0), lane(1), ADD, get(0), lane(2), ADD, get(0), lane(3), ADD, locals=[V128])
    m.func("shuffle", [], [I32], v128(0x03020100, 0x07060504, 0x0B0A0908, 0x0F0E0D0C), v128(0x13121110, 0x17161514, 0x1B1A1918, 0x1F1E1D1C),
           pre(0xFD, 13, bytes([31, 0, 16, 15] + [0] * 12)), lane(0))
    m.func("fsum", [F32], [F32], get(0), pre(0xFD, 19), pre(0xFD, 12, struct.pack("<4f", 1, 2, 3, 4)), pre(0xFD, 230), tee(1),
           pre(0xFD, 31, b"\x00"), get(1), pre(0xFD, 31, b"\x03"), b"\x92", locals=[V128])
    m.func("sat", [], [I32], i32(0xF0), pre(0xFD, 15), i32(0x20), pre(0xFD, 15), pre(0xFD, 112 - 1), pre(0xFD, 22, b"\x05"))
    m.func("memcpy", [], [I64], i32(0), i64(0x1122334455667788), mem(0x37, 3), i32(32), i32(0), pre(0xFD, 0, 4, 0), pre(0xFD, 11, 4, 0), i32(32), mem(0x29, 3))
    m.func("vec", [], [V128], v128(1, 2, 3, 4), v128(16, 16, 16, 16), pre(0xFD, 174))
    m.func("oob", [], [I32], i32(65521), pre(0xFD, 0, 4, 0), lane(0))
    return m.encode(), [
        Check("i32x4.dot_i16x8_s", "dot", [], [1 + 2 + 3 + 4 + 5 + 6 + 7 - 8]), Check("i8x16.shuffle", "shuffle", [], [0x0F10001F]),
        Check("f32x4.mul", "fsum", ["1.5"], [7.5]), Check("i8x16.add_sat_s", "sat", [], [0x10]),
        Check("v128.load / v128.store", "memcpy", [], [0x1122334455667788]),
        Check("v128 result of --invoke", "vec", [], [(17 | 18 << 32 | 19 << 64 | 20 << 96)], js=False),
        trap("v128.load out of bounds", "oob", "out of bounds memory access")]


@probe("relaxed-simd", "madd, swizzle, laneselect, dot products on implementation-independent inputs")
def _():
    m = Module()
    lane = lambda k: pre(0xFD, 27, bytes([k]))  # noqa: E731
    fc = lambda *x: pre(0xFD, 12, struct.pack("<4f", *x))  # noqa: E731
    m.func("madd", [], [F32], fc(2, 3, 4, 5), fc(10, 10, 10, 10), fc(1, 2, 3, 4), pre(0xFD, 0x105), pre(0xFD, 31, b"\x03"))
    m.func("nmadd", [], [F32], fc(2, 3, 4, 5), fc(10, 10, 10, 10), fc(1, 2, 3, 4), pre(0xFD, 0x106), pre(0xFD, 31, b"\x00"))
    m.func("swizzle", [], [I32], v128(0x13121110, 0x17161514, 0x1B1A1918, 0x1F1E1D1C), v128(0x0003050F, 0, 0, 0), pre(0xFD, 0x100), lane(0))
    m.func("select", [], [I32], v128(1, 2, 3, 4), v128(5, 6, 7, 8), v128(0, -1, 0, -1), pre(0xFD, 0x10B), tee(0), lane(0), i32(10), MUL, get(0), lane(1), ADD, locals=[V128])
    m.func("dot", [], [I32], v128(0x04030201, 0, 0, 0), v128(0x01010101, 0, 0, 0), v128(100, 0, 0, 0), pre(0xFD, 0x113), lane(0))
    m.func("q15", [], [I32], v128(0x40004000, 0, 0, 0), v128(0x40002000, 0, 0, 0), pre(0xFD, 0x111), lane(0))
    m.func("trunc", [], [I32], fc(-7.9, 1, 2, 3), pre(0xFD, 0x101), lane(0))
    return m.encode(), [
        Check("f32x4.relaxed_madd", "madd", [], [54]), Check("f32x4.relaxed_nmadd", "nmadd", [], [-19]),
        Check("i8x16.relaxed_swizzle", "swizzle", [], [0x1013151F]), Check("i32x4.relaxed_laneselect", "select", [], [52]),
        Check("i32x4.relaxed_dot_i8x16_i7x16_add_s", "dot", [], [110]), Check("i16x8.relaxed_q15mulr_s", "q15", [], [0x20001000]),
        Check("i32x4.relaxed_trunc_f32x4_s", "trunc", [], [-7])]


@probe("tail-call", "return_call / return_call_indirect far beyond any call stack")
def _():
    m = Module()
    t = m.type([I32, I64], [I64])
    m.func("sum", [I32, I64], [I64], get(0), EQZ, if_(I64, get(1), get(0) + i32(1) + SUB + get(1) + get(0) + b"\xad" + ADD64 + op(0x12, 0)))
    m.func("even", [I32, I64], [I64], get(0), EQZ, if_(I64, i64(1), get(0) + i32(1) + SUB + get(1) + i32(1) + op(0x13, t, 0)))
    m.func(None, [I32, I64], [I64], get(0), EQZ, if_(I64, i64(0), get(0) + i32(1) + SUB + get(1) + i32(0) + op(0x13, t, 0)))
    m.func("deep", [I32], [I32], get(0), EQZ, if_(I32, i32(0), get(0) + i32(1) + SUB + call(3) + i32(1) + ADD))
    m.tables = [FUNCREF + b"\x00\x02"]
    m.elems = [b"\x00" + i32(0) + END + vec([uleb(1), uleb(2)])]
    return m.encode(), [
        Check("return_call, 2,000,000 deep", "sum", [2000000, 0], [2000001000000]),
        Check("return_call_indirect, mutual, 1,000,001 deep", "even", [1000001, 0], [0]),
        trap("the same depth with plain calls exhausts the stack", "deep", "call stack exhausted", [2000000])]


@probe("extended-const", "arithmetic in global initializers and segment offsets")
def _():
    m = Module()
    m.mems = [b"\x00\x01"]
    m.tables = [FUNCREF + b"\x00\x08"]
    m.globals = [I32 + b"\x00" + i32(6) + i32(7) + MUL + i32(2) + SUB + END,
                 I64 + b"\x00" + i64(1 << 40) + i64(3) + MUL64 + i64(1) + ADD64 + END,
                 I32 + b"\x00" + gget(0) + i32(8) + ADD + END]
    m.datas = [b"\x00" + gget(0) + i32(2) + MUL + END + vec([b"\x2a"])]
    f = m.func(None, [], [I32], i32(77))
    m.elems = [b"\x00" + i32(1) + i32(2) + ADD + END + vec([uleb(f)])]
    m.func("g0", [], [I32], gget(0))
    m.func("g1", [], [I64], gget(1))
    m.func("g2", [], [I32], gget(2))
    m.func("data", [], [I32], i32(80), mem(LOAD8U, 0))
    m.func("elem", [], [I32], i32(3), b"\x11" + uleb(m.type([], [I32])) + b"\x00")
    return m.encode(), [
        Check("i32 initializer 6*7-2", "g0", [], [40]), Check("i64 initializer", "g1", [], [(3 << 40) + 1]),
        Check("global.get in an initializer", "g2", [], [48]), Check("data offset global*2", "data", [], [42]), Check("element offset 1+2", "elem", [], [77])]


@probe("multi-memory", "independent memories, cross-memory copy, per-memory bounds")
def _():
    m = Module()
    m.mems = [b"\x00\x01", b"\x01\x02\x04"]
    m.datas = [b"\x00" + i32(0) + END + vec([b"\x07"]), b"\x02\x01" + i32(0) + END + vec([b"\x09"])]
    m.func("both", [], [I32], i32(0), mem(LOAD8U, 0), i32(10), MUL, i32(0), mem(LOAD8U, 0, 0, 1), ADD)
    m.func("isolated", [], [I32], i32(100), i32(1234), mem(STORE, 2, 0, 1), i32(100), mem(LOAD, 2), i32(100), mem(LOAD, 2, 0, 1), ADD)
    m.func("copy", [], [I32], i32(8), i32(0), i32(1), pre(0xFC, 10, 0, 1), i32(8), mem(LOAD8U, 0))
    m.func("sizes", [], [I32], i32(1), op(0x40, 1), i32(100), MUL, op(0x3F, 1), i32(10), MUL, ADD, op(0x3F, 0), ADD)
    m.func("mem1", [], [I32], i32(100000), mem(LOAD, 2, 0, 1))
    m.func("mem0", [], [I32], i32(100000), mem(LOAD, 2))
    return m.encode(), [
        Check("load from memory 0 and 1", "both", [], [79]), Check("memory 1 store leaves memory 0 alone", "isolated", [], [1234]),
        Check("memory.copy between memories", "copy", [], [9]), Check("memory.grow / size of memory 1", "sizes", [], [231]),
        Check("address valid only in memory 1", "mem1", [], [0]), trap("same address in memory 0", "mem0", "out of bounds memory access")]


@probe("memory64", "i64 addresses, offsets and sizes; no 32-bit wrap-around")
def _():
    m = Module()
    m.mems = [b"\x05\x01\x04"]
    m.datas = [b"\x00" + i64(16) + END + vec([b"\x2a"])]
    m.func("load", [I64], [I32], get(0), mem(LOAD, 2))
    m.func("roundtrip", [I64, I64], [I64], get(0), get(1), mem(0x37, 3), get(0), mem(0x29, 3))
    m.func("grow", [I64], [I64, I64], get(0), op(0x40, 0), op(0x3F, 0))
    m.func("fill", [], [I64], i64(65528), i32(0x11), i64(8), pre(0xFC, 11, 0), i64(65528), mem(0x29, 3))
    m.func("bigoff", [], [I32], i64(0), mem(LOAD, 2, (1 << 32) + 16))
    return m.encode(), [
        Check("i64 address", "load", [16], [42]), Check("i64 store / load", "roundtrip", [4096, -5], [-5]),
        Check("memory.grow and memory.size are i64", "grow", [2], [1, 3]), Check("memory.grow beyond max", "grow", [1 << 33], [-1, 1]),
        Check("memory.fill with i64 operands", "fill", [], [0x1111111111111111]),
        trap("address 2^32 + 16 does not wrap to 16", "load", "out of bounds memory access", [(1 << 32) + 16]),
        trap("offset 2^32 + 16 does not wrap to 16", "bigoff", "out of bounds memory access")]


@probe("wide-arithmetic", "i64.{add128,sub128,mul_wide_s,mul_wide_u}", wasmtime=["-W", "wide-arithmetic=y"], node=False)
def _():
    m = Module()
    q = [I64] * 4
    m.func("add128", q, [I64, I64], get(0), get(1), get(2), get(3), pre(0xFC, 19))
    m.func("sub128", q, [I64, I64], get(0), get(1), get(2), get(3), pre(0xFC, 20))
    m.func("mul_s", [I64, I64], [I64, I64], get(0), get(1), pre(0xFC, 21))
    m.func("mul_u", [I64, I64], [I64, I64], get(0), get(1), pre(0xFC, 22))
    return m.encode(), [
        Check("i64.add128 carries", "add128", [-1, 5, 1, 7], [0, 13]), Check("i64.sub128 borrows", "sub128", [0, 5, 1, 2], [-1, 2]),
        Check("i64.mul_wide_s(-2, 3)", "mul_s", [-2, 3], [-6, -1]), Check("i64.mul_wide_u(2^64-1, 2^64-1)", "mul_u", [-1, -1], [1, -2])]


@probe("custom-page-sizes", "a memory of 1-byte pages with byte-exact bounds", wasmtime=["-W", "custom-page-sizes=y"], node=False)
def _():
    m = Module()
    m.mems = [b"\x09" + uleb(10) + uleb(100) + b"\x00"]
    m.datas = [b"\x00" + i32(0) + END + vec([bytes([b]) for b in b"0123456789"])]
    m.func("size", [], [I32], op(0x3F, 0))
    m.func("load", [I32], [I32], get(0), mem(LOAD8U, 0))
    m.func("grow", [I32], [I32, I32], get(0), op(0x40, 0), op(0x3F, 0))
    m.func("growload", [], [I32], i32(3), op(0x40, 0), DROP, i32(12), i32(7), mem(STORE8, 0), i32(12), mem(LOAD8U, 0))
    m.func("word", [I32], [I32], get(0), mem(LOAD, 0))
    w = Module()  # the WASI host must see a 20-byte memory, not 20 pages
    put = fd_write(w)
    w.mems = [b"\x09\x14\x14\x00"]
    export_mem(w)
    w.datas = [b"\x00" + i32(12) + END + uleb(6) + b"tiny!\n"]
    w.func("_start", [], [], put(12, 6))
    w.func("beyond", [], [], put(16, 5))
    return {"": m.encode(), "wasi": w.encode()}, [
        Check("WASI output from a 20-byte memory", None, [], b"tiny!\n", file="wasi"),
        trap("WASI refuses a buffer one byte too long", "beyond", "unreachable", file="wasi"),
        Check("memory.size counts bytes", "size", [], [10]), Check("last byte", "load", [9], [ord("9")]),
        Check("memory.grow by 3 bytes", "grow", [3], [10, 13]), Check("grown byte is usable", "growload", [], [7]), Check("memory.grow beyond max", "grow", [91], [-1, 10]),
        trap("byte 10 of 10", "load", "out of bounds memory access", [10]), trap("a word that straddles the end", "word", "out of bounds memory access", [7])]


@probe("branch-hinting", "metadata.code.branch_hint on br_if and if; hints never change results")
def _():
    m = Module()
    pfx = block(VOID, get(0), i32(3), b"\x70", EQZ, br_if(0), get(1), i32(1), ADD, set_(1))
    at = len(b"\x03" + VOID) + 2 + len(get(0) + i32(3) + b"\x70" + EQZ)
    cond = len(b"\x03" + VOID) + len(pfx) + len(get(0) + i32(1) + SUB + tee(0))
    m.func("count", [I32], [I32], loop(VOID, pfx, get(0), i32(1), SUB, tee(0), br_if(0)), get(1), locals=[I32], hints=[(at, 0), (cond, 1)])
    m.func("wrong", [I32], [I32], get(0), if_(I32, i32(10), i32(20)), hints=[(2, 0)])  # hinted "unlikely", always taken
    return m.encode(), [
        Check("hinted loop: n in 1..1000 not divisible by 3", "count", [1000], [667]),
        Check("a wrong hint does not change the result", "wrong", [1], [10]), Check("the other arm", "wrong", [0], [20])]


@probe("exceptions", "try_table, throw, throw_ref, exnref, tag payloads", wasmtime=["-W", "exceptions=y,function-references=y,gc=y"], node=["--experimental-wasm-exnref"])
def _():
    m = Module()
    m.tags = [m.type([I32], []), m.type([I32, I64], [])]
    thrower = m.func(None, [I32], [], get(0), EQZ, if_(VOID, i32(42) + op(0x08, 0)), get(0), i32(1), b"\x46", if_(VOID, i32(5) + i64(6) + op(0x08, 1)))
    pair = m.type([], [I32, I64])
    withref = m.type([], [I32, EXNREF])
    m.func("catch", [I32], [I32],
           block(I32, block(uleb(pair), b"\x1f" + VOID + vec([b"\x00" + uleb(0) + uleb(1), b"\x00" + uleb(1) + uleb(0)]), get(0), call(thrower), END, i32(-1), RETURN),
                 b"\xa7", ADD, i32(100), ADD, RETURN))
    m.func("all", [I32], [I32], block(VOID, b"\x1f" + VOID + vec([b"\x02" + uleb(0)]), get(0), call(thrower), END, i32(0), RETURN), i32(1))
    m.func("rethrow", [], [I32],  # catch_ref, then throw_ref into an outer handler: same payload
           block(I32, b"\x1f" + VOID + vec([b"\x00" + uleb(0) + uleb(0)]),
                 block(uleb(withref), b"\x1f" + VOID + vec([b"\x01" + uleb(0) + uleb(0)]), i32(0), call(thrower), END, UNREACHABLE),
                 b"\x0a", END, UNREACHABLE), i32(1), ADD)
    m.func("uncaught", [], [], i32(0), call(thrower))
    m.func("nullref", [], [], b"\xd0" + EXNREF, b"\x0a")
    return m.encode(), [
        Check("catch with an i32 payload", "catch", [0], [42]), Check("catch with two payload values", "catch", [1], [111]), Check("no throw", "catch", [2], [-1]),
        Check("catch_all", "all", [0], [1]), Check("catch_all, no throw", "all", [2], [0]), Check("catch_ref + throw_ref", "rethrow", [], [43]),
        trap("uncaught exception", "uncaught", "uncaught exception"), trap("throw_ref of null", "nullref", "null exception reference")]


@probe("legacy-exceptions", "try / catch / catch_all / rethrow / delegate", wasmtime=False)
def _():
    m = Module()
    m.tags = [m.type([I32], [])]
    t = m.func(None, [I32], [], get(0), if_(VOID, get(0) + op(0x08, 0)))
    m.func("catch", [I32], [I32], b"\x06" + I32, get(0), call(t), i32(-1), op(0x07, 0), i32(2), MUL, END)
    m.func("rethrow", [], [I32], b"\x06" + I32, b"\x06" + I32, i32(9), call(t), i32(0), b"\x19", op(0x09, 0), END, op(0x07, 0), i32(1), ADD, END)
    m.func("delegate", [], [I32], b"\x06" + I32, b"\x06" + I32, b"\x06" + I32, i32(5), call(t), i32(0), op(0x18, 1), op(0x07, 0), DROP, i32(111), END, op(0x07, 0), END)
    m.func("uncaught", [], [], i32(1), call(t))
    return m.encode(), [
        Check("try / catch", "catch", [21], [42]), Check("no throw", "catch", [0], [-1]), Check("catch_all + rethrow", "rethrow", [], [10]),
        Check("delegate skips the middle handler", "delegate", [], [5]), trap("uncaught exception", "uncaught", "uncaught exception")]


@probe("threads", "shared memory and 0xFE atomics, one agent", wasmtime=["-W", "threads=y,shared-memory=y"])
def _():
    m = Module()
    m.mems = [b"\x03\x01\x02"]
    at = lambda code, align: pre(0xFE, code, align, 0)  # noqa: E731
    m.func("add", [], [I32, I32], i32(8), i32(40), at(0x17, 2), i32(8), i32(2), at(0x1E, 2), i32(8), at(0x10, 2))
    m.func("cmpxchg", [], [I64, I64, I64], i32(16), i64(7), at(0x18, 3), i32(16), i64(7), i64(9), at(0x49, 3), i32(16), i64(7), i64(1), at(0x49, 3), i32(16), at(0x11, 3))
    m.func("rmw8", [], [I32], i32(24), i32(0xFF), at(0x19, 0), i32(24), i32(1), at(0x20, 0), DROP, i32(24), mem(LOAD, 2))  # wraps within the byte
    m.func("wait", [], [I32, I32, I32], i32(32), i32(1), i64(0), at(0x01, 2), i32(32), i32(0), i64(1000), at(0x01, 2), i32(32), i32(1), at(0x00, 2), b"\xfe\x03\x00")
    m.func("unaligned", [], [I32], i32(9), at(0x10, 2))
    return m.encode(), [
        Check("i32.atomic.rmw.add", "add", [], [40, 42]), Check("i64.atomic.rmw.cmpxchg, hit then miss", "cmpxchg", [], [7, 9, 9]),
        Check("i32.atomic.rmw8.add_u wraps in its byte", "rmw8", [], [0]),
        Check("wait32: not-equal, timed-out; notify: 0 woken", "wait", [], [1, 2, 0]),
        trap("unaligned atomic", "unaligned", "unaligned atomic")]


@probe("typed-function-references", "call_ref, return_call_ref, br_on_null, ref.as_non_null", wasmtime=["-W", "function-references=y,gc=y"])
def _():
    m = Module()
    t = m.type([I32], [I32])
    inc = m.func(None, [I32], [I32], get(0), i32(1), ADD)
    dbl = m.func(None, [I32], [I32], get(0), i32(2), MUL)
    m.elems = [b"\x03\x00" + vec([uleb(inc), uleb(dbl)])]
    app = m.func(None, [ref(t), I32], [I32], get(1), get(0), op(0x14, t))
    m.func("apply", [I32], [I32], b"\xd2" + uleb(dbl), b"\xd2" + uleb(inc), get(0), call(app), call(app))
    loop_t = len(m.types)
    m.types.append(fn([I32], [I32]))  # unused duplicate type: canonically equal to t
    m.func("retref", [I32], [I32], get(0), b"\xd2" + uleb(inc), op(0x15, loop_t))
    m.func("onnull", [I32], [I32], block(VOID, i32(5), b"\xd0" + sleb(t), b"\xd2" + uleb(inc), get(0), b"\x1c\x01" + refnull(t), op(0xD5, 0), op(0x14, t), RETURN), i32(-1))
    m.func("nonnull", [], [I32], i32(1), b"\xd0" + sleb(t), b"\xd4", op(0x14, t))
    m.func("nullcall", [], [I32], i32(1), b"\xd0" + sleb(t), op(0x14, t))
    return m.encode(), [
        Check("(ref $t) parameter + call_ref", "apply", [20], [42]), Check("return_call_ref, equal types", "retref", [6], [7]),
        Check("br_on_null taken", "onnull", [1], [-1]), Check("br_on_null not taken", "onnull", [0], [6]),
        trap("ref.as_non_null of null", "nonnull", "null reference"), trap("call_ref of null", "nullcall", "null reference")]


@probe("gc", "structs, arrays, i31, subtyping, casts, collection under pressure", wasmtime=["-W", "gc=y,function-references=y"])
def _():
    base = b"\x50\x00" + b"\x5f" + vec([I32 + b"\x01"])
    sub = b"\x4f" + vec([uleb(0)]) + b"\x5f" + vec([I32 + b"\x01", I64 + b"\x00"])
    arr = b"\x5e" + I32 + b"\x01"
    node = b"\x4e" + vec([b"\x5f" + vec([I32 + b"\x00", refnull(3) + b"\x00"])])
    m = Module(base, sub, arr, node)
    gc = lambda c, *i: pre(0xFB, c, *i)  # noqa: E731
    m.func("struct", [I32], [I32], get(0), gc(0, 0), tee(1), get(1), gc(2, 0, 0), i32(1), ADD, gc(5, 0, 0), get(1), gc(2, 0, 0), locals=[refnull(0)])
    m.func("cast", [], [I64], i32(1), i64(77), gc(0, 1), set_(0), get(0), gc(0x16, sleb(1)), gc(2, 1, 1), locals=[refnull(0)])
    m.func("test", [], [I32], i32(1), gc(0, 0), gc(0x14, sleb(1)), i32(1), i64(2), gc(0, 1), gc(0x14, sleb(1)), i32(10), MUL, ADD)
    m.func("array", [I32], [I32], i32(3), get(0), gc(6, 2), tee(1), i32(1), i32(40), gc(0xE, 2), get(1), gc(0xF), get(1), i32(1), gc(0xB, 2), ADD, get(1), i32(0), gc(0xB, 2), ADD, locals=[refnull(2)])
    m.func("i31", [], [I32, I32], i32(-1), gc(0x1C), gc(0x1D), i32(-1), gc(0x1C), gc(0x1E))
    m.func("list", [I32], [I32], block(VOID, loop(VOID, get(0), EQZ, br_if(1), get(0), get(1), gc(0, 3), set_(1), get(0), i32(1), SUB, set_(0), br(0))),
           loop(VOID, get(2), get(1), gc(2, 3, 0), ADD, set_(2), get(1), gc(2, 3, 1), tee(1), b"\xd1", EQZ, br_if(0)), get(2), locals=[refnull(3), I32])
    m.func("churn", [I32], [I32], loop(VOID, get(0), i32(64), gc(6, 2), set_(1), get(0), i32(1), SUB, tee(0), br_if(0)), get(1), i32(63), gc(0xB, 2), locals=[refnull(2)])
    m.func("badcast", [], [I64], i32(1), gc(0, 0), gc(0x16, sleb(1)), gc(2, 1, 1))
    m.func("nullget", [], [I32], b"\xd0" + sleb(0), gc(2, 0, 0))
    m.func("aoob", [], [I32], i32(0), i32(4), gc(6, 2), i32(4), gc(0xB, 2))
    w = Module(b"\x4e" + vec([base, b"\x5e\x78\x01"]), b"", sub)  # what a managed-language toolchain emits: rec groups + WASI
    put = fd_write(w)
    w.mems = [b"\x00\x01"]
    export_mem(w)
    w.datas = [b"\x01" + uleb(8) + b"from gc\n"]
    w.func("_start", [], [], i32(0), i32(8), gc(9, 1, 0), set_(0),
           loop(VOID, i32(64), get(1), ADD, get(0), get(1), gc(0xD, 1), mem(STORE8, 0), get(1), i32(1), ADD, tee(1), get(0), gc(0xF), b"\x49", br_if(0)),
           put(64, 8), locals=[refnull(1), I32])
    return {"": m.encode(), "wasi": w.encode()}, [
        Check("WASI command with a byte array and a recursion group", None, [], b"from gc\n", file="wasi"),
        Check("struct.new / get / set", "struct", [41], [42]), Check("ref.cast to a subtype", "cast", [], [77]), Check("ref.test", "test", [], [10]),
        Check("array.new / set / get / len", "array", [5], [5 + 40 + 3]), Check("i31.get_s / get_u", "i31", [], [-1, 0x7FFFFFFF]),
        Check("linked list of 1000 nodes", "list", [1000], [500500]), Check("100,000 arrays of 64 (25 MB of garbage)", "churn", [100000], [1]),
        trap("failing ref.cast", "badcast", "cast failure"), trap("struct.get of null", "nullget", "null reference"),
        trap("array.get out of bounds", "aoob", "out of bounds array access")]


@probe("stack-switching", "cont.new, cont.bind, suspend, resume, resume_throw, switch",
       wasmtime=["-W", "stack-switching=y,function-references=y,gc=y,exceptions=y"], node=False)
def _():
    # type 0: gen body [] -> []; 1: its continuation; 2: [i32] -> []; 3: its continuation
    m = Module(fn([], []), b"\x5d" + sleb(0), fn([I32], []), b"\x5d" + sleb(2))
    m.tags = [m.type([I32], []), m.type([], [I32])]
    m.mems = [b"\x00\x01"]
    gen = m.func(None, [], [], i32(0), set_(0), loop(VOID, get(0), i32(1), ADD, tee(0), op(0xE2, 0), get(0), i32(5), b"\x47", br_if(0)), locals=[I32])
    down = m.func(None, [I32], [], loop(VOID, get(0), op(0xE2, 0), get(0), i32(1), SUB, tee(0), br_if(0)))
    echo = m.func(None, [], [], op(0xE2, 1), i32(2), MUL, op(0xE2, 0))
    m.elems = [b"\x03\x00" + vec([uleb(gen), uleb(down), uleb(echo)])]
    on = m.type([], [I32, refnull(1)])
    # digits of everything the generator yields: 1..5 -> 12345
    drive = [loop(VOID, block(uleb(on), get(1), b"\xe3" + uleb(1) + vec([b"\x00" + uleb(0) + uleb(0)]), get(2), RETURN),
                  set_(1), set_(0), get(2), i32(10), MUL, get(0), ADD, set_(2), br(0)), UNREACHABLE]
    m.func("generate", [], [I32], b"\xd2" + uleb(gen), op(0xE0, 1), set_(1), *drive, locals=[I32, refnull(1), I32])
    m.func("bind", [I32], [I32], get(0), b"\xd2" + uleb(down), op(0xE0, 3), op(0xE1, 3, 1), set_(1), *drive, locals=[refnull(1), I32])
    # a value travels into the continuation: suspend $ask : [] -> [i32]
    ask = len(m.types)
    m.types.append(b"\x5d" + sleb(2))
    onask = m.type([], [refnull(ask)])
    m.func("ask", [I32], [I32],
           block(uleb(on), get(0), block(uleb(onask), b"\xd2" + uleb(echo), op(0xE0, 1), b"\xe3" + uleb(1) + vec([b"\x00" + uleb(1) + uleb(0)]), UNREACHABLE),
                 b"\xe3" + uleb(ask) + vec([b"\x00" + uleb(0) + uleb(0)]), UNREACHABLE), DROP)
    # symmetric: main resumes `a` (on $1 switch); a switches to b, passing its own continuation; b switches back
    w = Module(b"\x4e" + vec([fn([refnull(1)], [I32]), b"\x5d" + sleb(0)]), b"")
    w.tags = [w.type([], [I32])]
    w.globals = [I32 + b"\x01" + i32(0) + END]
    b_ = w.func(None, [], [], i32(5), gset(0), get(0), op(0xE6, 1, 0), DROP, i32(-1), type=0)
    a_ = w.func(None, [], [], b"\xd2" + uleb(b_), op(0xE0, 1), op(0xE6, 1, 0), DROP, gget(0), i32(8), MUL, type=0)
    w.elems = [b"\x03\x00" + vec([uleb(a_), uleb(b_)])]
    w.func("switch", [], [I32], b"\xd0" + sleb(1), b"\xd2" + uleb(a_), op(0xE0, 1), b"\xe3" + uleb(1) + vec([b"\x01" + uleb(0)]))
    t = Module(fn([], []), b"\x5d" + sleb(0))
    t.tags = [t.type([I32], [])]
    body = t.func(None, [], [], UNREACHABLE)
    t.elems = [b"\x03\x00" + vec([uleb(body)])]
    t.func("throwin", [], [I32], block(I32, b"\x1f" + VOID + vec([b"\x00" + uleb(0) + uleb(0)]),
                                       i32(31), b"\xd2" + uleb(body), op(0xE0, 1), b"\xe4" + uleb(1) + uleb(0) + b"\x00", END, i32(-1)))
    m.func("twice", [], [], b"\xd2" + uleb(down), op(0xE0, 3), set_(0), i32(0), get(0), op(0xE1, 3, 1), DROP, i32(0), get(0), op(0xE1, 3, 1), DROP, locals=[refnull(3)])
    m.func("unhandled", [], [], i32(1), op(0xE2, 0))
    return {"": m.encode(), "throw": t.encode(), "switch": w.encode()}, [
        Check("generator: suspend / resume", "generate", [], [12345]), Check("cont.bind supplies an argument", "bind", [4], [4321]),
        Check("a value passed into the continuation", "ask", [21], [42]),
        Check("switch there and back", "switch", [], [40], file="switch"), Check("resume_throw raises inside the continuation", "throwin", [], [31], file="throw"),
        trap("resuming a consumed continuation", "twice", "continuation already consumed"), trap("suspend without a handler", "unhandled", "unhandled tag")]


# ---- WASI and the Component Model ----
HELLO = b"hello from wasi preview "


@probe("wasi-p1", "stdout, stdin, arguments, environment, preopened files, exit status", files_dir={"in.txt": b"from a file\n"}, node=False)
def _():
    m = Module()
    P1 = "wasi_snapshot_preview1"
    imp = lambda n, p: m.import_func(P1, n, p, [I32])  # noqa: E731
    write, read = imp("fd_write", [I32] * 4), imp("fd_read", [I32] * 4)
    sizes, args = imp("args_sizes_get", [I32] * 2), imp("args_get", [I32] * 2)
    esizes, env = imp("environ_sizes_get", [I32] * 2), imp("environ_get", [I32] * 2)
    popen = imp("path_open", [I32] * 5 + [I64, I64, I32, I32])
    exit_ = m.import_func(P1, "proc_exit", [I32], [])
    m.mems = [b"\x00\x01"]
    export_mem(m)
    text = HELLO + b"1\n"
    m.datas = [b"\x00" + i32(1024) + END + uleb(len(text) + 6) + text + b"in.txt"]
    st = lambda a, *v: i32(a) + b"".join(v) + mem(STORE, 2)  # noqa: E731
    ld = lambda a: i32(a) + mem(LOAD, 2)  # noqa: E731
    put = m.func(None, [I32, I32], [], st(0, get(0)), st(4, get(1)), i32(1), i32(0), i32(1), i32(8), call(write), DROP)
    cat = m.func(None, [I32], [], block(VOID, loop(VOID, st(0, i32(4096)), st(4, i32(512)), get(0), i32(0), i32(1), i32(12), call(read), br_if(1), ld(12), EQZ, br_if(1),
                                                                     i32(4096), ld(12), call(put), br(0))))
    # every argument and environment string with its NUL turned into a newline
    strs = lambda sz, g: (i32(16) + i32(20) + call(sz) + DROP + i32(2048) + i32(8192) + call(g) + DROP + i32(0) + set_(0) +  # noqa: E731
                          block(VOID, loop(VOID, get(0), ld(20), b"\x4f", br_if(1), i32(8192), get(0), ADD, mem(LOAD8U, 0), EQZ,
                                           if_(VOID, i32(8192) + get(0) + ADD + i32(10) + mem(STORE8, 0)), get(0), i32(1), ADD, set_(0), br(0))) +
                          i32(8192) + ld(20) + call(put))
    m.func("_start", [], [], i32(1024), i32(len(text)), call(put), strs(sizes, args), strs(esizes, env), i32(0), call(cat),
           i32(3), i32(0), i32(1024 + len(text)), i32(6), i32(0), i64(2), i64(0), i32(0), i32(24), call(popen), if_(VOID, i32(99) + call(exit_)),
           ld(24), call(cat), i32(7), call(exit_), UNREACHABLE, locals=[I32])
    return m.encode(), [
        Check("command run", None, ["one", "two words"], text + b"wasi-p1.wasm\none\ntwo words\nKEY=value\nstdin\nfrom a file\n", 7,
              flags=["--env", "KEY=value", "--dir", "{dir}::/data"], stdin=b"stdin\n"),
        Check("no preopen, no file", None, [], text + b"wasi-p1.wasm\n", 99)]


def libc():
    """memory + a bump allocator, in a module of its own so that canonical options can name them early"""
    m = Module()
    m.mems = [b"\x00\x02"]
    m.globals = [I32 + b"\x01" + i32(65536) + END]
    export_mem(m)
    m.func("cabi_realloc", [I32] * 4, [I32], gget(0), get(2), ADD, i32(1), SUB, i32(0), get(2), SUB, b"\x71", tee(4), get(3), ADD, gset(0),
           get(0), if_(VOID, get(4) + get(0) + get(1) + pre(0xFC, 10, 0, 0)), get(4), locals=[I32])
    return m.encode()


class Guest:
    """a component with a libc instance; core modules import env.memory and whatever else is given"""

    def __init__(self):
        self.c = Component()
        self.libc = self.c.core_instance(self.c.core_module(libc()))
        self.mem, self.realloc = self.c.core_alias(self.libc, "memory", CMEM), self.c.core_alias(self.libc, "cabi_realloc")

    def core(self, m, imports):
        return self.c.core_instance(self.c.core_module(m.encode()), [("env", self.libc), ("up", self.c.core_exports([(n, CFUNC, i) for n, i in imports]))])


def core_guest():
    m = Module()
    m.imports = [name("env") + name("memory") + b"\x02\x00\x02"]
    return m, m.import_func("env", "cabi_realloc", [I32] * 4, [I32])


@probe("wasi-p2", "wasi:cli command: stdout, arguments, clocks, random, exit-with status", node=False)
def _():
    g = Guest()
    c = g.c
    out, env, ex, st = "wasi:cli/stdout", "wasi:cli/environment", "wasi:cli/exit", "wasi:io/streams"
    mono, rnd = "wasi:clocks/monotonic-clock", "wasi:random/random"
    flush = "[method]output-stream.blocking-write-and-flush"
    w = WasiImports(c, "0.2.0", [(out, "get-stdout"), (env, "get-arguments"), (ex, "exit"), (st, flush), (mono, "now"), (rnd, "get-random-u64")])
    low = lambda i, n, **kw: c.lower(c.alias(w.inst[i], n, FUNC), **kw)  # noqa: E731
    m, _ = core_guest()
    get_out = m.import_func("up", "stdout", [], [I32])
    write = m.import_func("up", "write", [I32] * 4, [])
    args = m.import_func("up", "args", [I32], [])
    quit_ = m.import_func("up", "exit", [I32], [])
    now = m.import_func("up", "now", [], [I64])
    rand = m.import_func("up", "rand", [], [I64])
    drop = m.import_func("up", "drop", [I32], [])
    text = HELLO + b"2\n"
    m.datas = [b"\x00" + i32(1024) + END + uleb(len(text) + 1) + text + b"\n"]
    ld = lambda *a: b"".join(a) + mem(LOAD, 2)  # noqa: E731
    put = m.func(None, [I32, I32], [], call(get_out), tee(2), get(0), get(1), i32(0), call(write), get(2), call(drop), i32(0), mem(LOAD8U, 0), if_(VOID, UNREACHABLE), locals=[I32])
    m.func("run", [], [I32], i32(1024), i32(len(text)), call(put), i32(16), call(args), i32(1), set_(0),  # skip argv[0]
           block(VOID, loop(VOID, get(0), ld(i32(20)), b"\x4f", br_if(1),
                            ld(ld(i32(16)), get(0), i32(8), MUL, ADD), ld(ld(i32(16)), get(0), i32(8), MUL, ADD, i32(4), ADD), call(put),
                            i32(1024 + len(text)), i32(1), call(put), get(0), i32(1), ADD, set_(0), br(0))),
           call(now), call(now), b"\x56", if_(VOID, UNREACHABLE),       # monotonic
           call(rand), call(rand), b"\x51", if_(VOID, UNREACHABLE),     # two equal 64-bit draws: not random
           ld(i32(20)), i32(1), b"\x46", if_(VOID, i32(1) + call(quit_)), i32(0), locals=[I32])
    i = g.core(m, [("stdout", low(out, "get-stdout")), ("write", low(st, flush, mem=g.mem)),
                   ("args", low(env, "get-arguments", mem=g.mem, realloc=g.realloc)), ("exit", low(ex, "exit")),
                   ("now", low(mono, "now")), ("rand", low(rnd, "get-random-u64")),
                   ("drop", c.canon_resource("drop", w.type(st, "output-stream")[0]))])
    run = c.lift(c.core_alias(i, "run"), c.func_type([], ("result", None, None)))
    c.export("wasi:cli/run@0.2.0", INSTANCE, c.instance_exports([("run", FUNC, run)]))
    return c.encode(), [
        Check("command run", None, ["one", "déjà vu"], text + "one\ndéjà vu\n".encode()),
        Check("exit(err) is exit status 1", None, [], text, 1)]


@probe("component-model", "two linked components, UTF-8 to UTF-16 strings, lists, records, resources", node=False)
def _():
    POINT = ("record", [("x", "s32"), ("y", "s32")])
    api = {"shout": ([("s", "string")], "string"), "sum": ([("xs", ("list", "s32"))], "s64"), "flip": ([("p", "point")], "point")}
    # provider: works on UTF-16 text in its own memory
    g = Guest()
    p = g.c
    p.define("point", POINT)
    m, alloc = core_guest()
    sh = lambda a, v: i32(a) + v + mem(STORE, 2)  # noqa: E731
    m.func("shout", [I32, I32], [I32], i32(0), i32(0), i32(2), get(1), i32(1), ADD, i32(2), MUL, call(alloc), tee(2), get(0), get(1), i32(2), MUL, pre(0xFC, 10, 0, 0),
           get(2), get(1), i32(2), MUL, ADD, i32(0x21), mem(0x3B, 1), sh(16, get(2)), sh(20, get(1) + i32(1) + ADD), i32(16), locals=[I32])
    m.func("sum", [I32, I32], [I64], block(VOID, loop(VOID, get(1), EQZ, br_if(1), get(2), get(0), mem(0x34, 2), ADD64, set_(2), get(0), i32(4), ADD, set_(0),
                                                      get(1), i32(1), SUB, set_(1), br(0))), get(2), locals=[I64])
    m.func("flip", [I32, I32], [I32], sh(16, get(1)), sh(20, get(0)), i32(16))
    i = g.core(m, [])
    for n, (ps, r) in api.items():
        p.export(n, FUNC, p.lift(p.core_alias(i, n), p.func_type(ps, r), mem=g.mem, realloc=g.realloc, enc=UTF16))
    # consumer: UTF-8 memory, forwards to the provider, and owns a resource with a destructor
    g = Guest()
    c = g.c
    it = InstanceType()
    it.define("point", POINT)
    for n, (ps, r) in api.items():
        it.func(n, ps, r)
    up = c.import_instance("up", it)
    c.names["point"] = c.alias(up, "point", 3)
    c.exprs["point"] = POINT
    d = Module()
    d.globals = [I32 + b"\x01" + i32(0) + END]
    d.func("dtor", [I32], [], gget(0), get(0), ADD, gset(0))
    d.func("total", [], [I32], gget(0))
    di = c.core_instance(c.core_module(d.encode()))
    r = c.resource("handle", c.core_alias(di, "dtor"))
    m, _ = core_guest()
    f = {n: m.import_func("up", n, [I32, I32] + ([] if n == "sum" else [I32]), [I64] if n == "sum" else []) for n in api}
    new, rep, drp = m.import_func("up", "new", [I32], [I32]), m.import_func("up", "rep", [I32], [I32]), m.import_func("up", "drop", [I32], [])
    total = m.import_func("up", "total", [], [I32])
    for n in ("shout", "flip"):
        m.func(n, [I32, I32], [I32], get(0), get(1), i32(32), call(f[n]), i32(32))
    m.func("sum", [I32, I32], [I64], get(0), get(1), call(f["sum"]))
    m.func("life", [], [I32], i32(40), call(new), tee(0), call(rep), get(0), call(drp), call(total), i32(100), MUL, ADD, locals=[I32])
    lowered = [(n, c.lower(c.alias(up, n, FUNC), mem=g.mem, realloc=g.realloc, enc=UTF8)) for n in api]
    i = g.core(m, lowered + [(op_, c.canon_resource(op_, r)) for op_ in ("new", "rep", "drop")] + [("total", c.core_alias(di, "total"))])
    for n, (ps, res) in api.items():
        c.export(n, FUNC, c.lift(c.core_alias(i, n), c.func_type(ps, res), mem=g.mem, realloc=g.realloc, enc=UTF8))
    c.export("life", FUNC, c.lift(c.core_alias(i, "life"), c.func_type([], "u32")))
    root = Component()
    pi = root.instantiate(root.component(p))
    ci = root.instantiate(root.component(c), [("up", INSTANCE, pi)])
    root.define("point", POINT)
    for n, (ps, res) in {**api, "life": ([], "u32")}.items():
        root.export(n, FUNC, root.alias(ci, n, FUNC), b"\x01" + uleb(root.func_type(ps, res)))
    return root.encode(), [
        Check("string: UTF-8 -> UTF-16 -> UTF-8", "shout", ['"héllo ✓ 😀"'], '"héllo ✓ 😀!"\n'.encode()),
        Check("list<s32>", "sum", ["[1, -2, 2147483647, 2147483647]"], [4294967293]), Check("record", "flip", ["{x: 3, y: -4}"], ["{x: -4, y: 3}"]),
        Check("resource: new, rep, drop runs the destructor", "life", [], [4040])]


# ------------------------------------------------------------------------------------------------
# Runners
# ------------------------------------------------------------------------------------------------
def invoke_args(check, path, tmp):
    flags = [f.replace("{dir}", os.path.join(tmp, "dir")) for f in check.flags]
    return flags, (["--invoke", check.export] if check.export else []), path


def run_clever(binary, mode, check, path, tmp):
    flags, inv, path = invoke_args(check, path, tmp)
    cmd = [binary, "run", mode, "--stats", *flags, *inv, path, "--", *check.args]
    try:
        r = subprocess.run(cmd, input=check.stdin, capture_output=True, timeout=60)
    except subprocess.TimeoutExpired:
        return ["timed out"], None
    err = r.stderr.decode(errors="replace")
    stat = re.search(r"funcs=(\d+).*? native=(\d+)", err)
    err = "".join(line for line in err.splitlines(True) if not line.startswith("[clever-wasm]"))
    bad = []
    if r.stdout != check.out:
        bad.append(f"stdout {r.stdout!r}, expected {check.out!r}")
    if r.returncode != check.rc:
        bad.append(f"exit status {r.returncode}, expected {check.rc}")
    if check.err is None and err.strip():
        bad.append(f"unexpected stderr {err.strip()[:200]!r}")
    elif check.err is not None and check.err not in err:
        bad.append(f"stderr {err.strip()[:200]!r} lacks {check.err!r}")
    if bad and err.strip() and "stderr" not in " ".join(bad):
        bad.append(f"stderr {err.strip()[:200]!r}")
    return bad, (int(stat[1]), int(stat[2])) if stat else None


def number(s):
    try:
        return float(s) if any(c in s for c in ".en") else int(s)
    except ValueError:
        return s


def run_wasmtime(exe, extra, check, path, tmp, component):
    flags, inv, path = invoke_args(check, path, tmp)
    if component and check.export:
        inv = ["--invoke", f"{check.export}({', '.join(check.args)})"]
        tail = [path]
    else:
        tail = ["--", path, *check.args] if check.export else [path, *check.args]
    r = subprocess.run([exe, "run", "-W", "timeout=60s", *extra, *flags, *inv, *tail], input=check.stdin, capture_output=True, timeout=90)
    if check.rc == TRAP:
        ran = b"error while executing" in r.stderr or b"failed to invoke" in r.stderr
        return [] if r.returncode != 0 and ran and not r.stdout else [f"no trap: exit {r.returncode} {r.stderr[-200:]!r}"]
    same = r.stdout == check.out or [number(x) for x in r.stdout.decode(errors="replace").split("\n")] == [number(x) for x in check.out.decode().split("\n")]
    return [] if same and r.returncode == check.rc else [f"exit {r.returncode}, stdout {r.stdout!r}, stderr {r.stderr[-300:]!r}; expected {check.rc}, {check.out!r}"]


NODE_JS = r"""
const fs = require('fs'), [path, name, sig, ...args] = process.argv.slice(1);
const inst = new WebAssembly.Instance(new WebAssembly.Module(fs.readFileSync(path)), {});
let r;
try { r = inst.exports[name](...args.map((a, i) => sig[i] === 'I' ? BigInt.asIntN(64, BigInt(a)) : Number(a.replace('inf', 'Infinity')))); }
catch (e) { console.log('TRAP ' + e.constructor.name + ': ' + e.message); process.exit(0); }
for (const v of r === undefined ? [] : Array.isArray(r) ? r : [r]) console.log(String(v));
"""


def param_sig(wasm, export):
    """'i' 'I' 'f' 'F' per parameter of an exported function whose type is a plain function type"""
    p, types, imported, funcs, exports = 8, [], 0, [], {}

    def u():
        nonlocal p
        v = s = 0
        while True:
            b = wasm[p]
            p += 1
            v |= (b & 127) << s
            s += 7
            if b < 128:
                return v
    while p < len(wasm):
        sid = wasm[p]
        p += 1
        size = u()
        end = p + size
        if sid == 3:
            funcs = [u() for _ in range(u())]
        elif sid == 7:
            for _ in range(u()):
                k = u()
                n = wasm[p:p + k].decode()
                p += k
                kind = wasm[p]
                p += 1
                exports[n] = (kind, u())
        p = end
    return funcs[exports[export][1] - imported]


def run_node(exe, flags, check, path, module):
    sig = "".join({I32: "i", I64: "I", F32: "f", F64: "F"}.get(t, "?") for t in module)
    r = subprocess.run([exe, *flags, "-e", NODE_JS, path, check.export, sig, *check.args], capture_output=True, text=True, timeout=90)
    if r.returncode:
        return [f"node: {r.stderr.strip().splitlines()[-1] if r.stderr.strip() else r.returncode}"]
    if check.rc == TRAP:
        return [] if r.stdout.startswith("TRAP ") else [f"no trap: {r.stdout!r}"]
    got, want = r.stdout.split("\n"), check.out.decode().split("\n")
    return [] if [number(x) for x in got] == [number(x) for x in want] else [f"{r.stdout!r}, expected {check.out!r}"]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "out", "clever-wasm"))
    ap.add_argument("-k", metavar="FEATURE", help="only features whose id contains this")
    ap.add_argument("-v", "--verbose", action="store_true", help="print every check")
    ap.add_argument("--json", metavar="OUT")
    ap.add_argument("--wasmtime", metavar="PATH")
    ap.add_argument("--node", metavar="PATH")
    ap.add_argument("--emit", metavar="DIR")
    a = ap.parse_args()
    if a.emit:
        os.makedirs(a.emit, exist_ok=True)
        for p in PROBES:
            for k, data in p.files.items():
                with open(os.path.join(a.emit, p.id + (f".{k}" if k else "") + ".wasm"), "wb") as f:
                    f.write(data)
        print(f"wrote {sum(len(p.files) for p in PROBES)} files to {a.emit}")
        return 0
    binary = os.path.abspath(a.bin)
    if not os.access(binary, os.X_OK):
        sys.exit(f"{binary} not found: run tools/build_cli.sh")
    host = f"{platform.system().lower()}/{platform.machine()}"
    selected = [p for p in PROBES if not a.k or a.k in p.id]
    rows, peers = [], {"wasmtime": [0, 0], "node": [0, 0]}
    print(f"{binary} on {host}: {len(selected)} features\n")
    print(f"  {'feature':27}{'checks':>8}  {'native':>7}  probe")
    with tempfile.TemporaryDirectory(prefix="cw25-") as tmp:
        for p in selected:
            paths = {}
            for k, data in p.files.items():
                paths[k] = os.path.join(tmp, p.id + (f".{k}" if k else "") + ".wasm")
                with open(paths[k], "wb") as f:
                    f.write(data)
            if p.files_dir:
                os.makedirs(os.path.join(tmp, "dir"), exist_ok=True)
                for n, data in p.files_dir.items():
                    with open(os.path.join(tmp, "dir", n), "wb") as f:
                        f.write(data)
            fails, native, checks = [], None, []
            for c in p.checks:
                path = paths[c.file or ""]
                is_component = p.files[c.file or ""][4:8] == b"\x0d\0\1\0"
                for mode in ("--jit", "--interp"):
                    bad, stat = run_clever(binary, mode, c, path, tmp)
                    if mode == "--jit" and stat and not c.file:
                        native = stat
                    fails += [f"{mode} {c.what}: {b}" for b in bad]
                    checks.append({"mode": mode[2:], "check": c.what, "ok": not bad})
                for peer, exe, extra in (("wasmtime", a.wasmtime, p.wasmtime), ("node", a.node, p.node)):
                    if not exe or extra is False or (peer == "node" and (is_component or c.file or not c.export or not c.js)):
                        continue
                    if peer == "wasmtime":
                        bad = run_wasmtime(exe, extra or [], c, path, tmp, is_component)
                    else:
                        ti = param_sig(p.files[c.file or ""], c.export)
                        bad = run_node(exe, extra or [], c, path, node_params(p.files[c.file or ""], ti))
                    peers[peer][0] += not bad
                    peers[peer][1] += 1
                    fails += [f"{peer} {c.what}: {b}" for b in bad]
            ok = not fails
            n = sum(1 for c in checks if c["ok"])
            rows.append({"feature": p.id, "probe": p.title, "ok": ok, "passed": n, "total": len(checks),
                         "native": native and native[1], "funcs": native and native[0], "checks": checks, "failures": fails})
            print(f"{'✓' if ok else '✗'} {p.id:27}{n:>4}/{len(checks):<3}  {f'{native[1]}/{native[0]}' if native else '-':>7}  {p.title}")
            if a.verbose:
                for c in p.checks:
                    print(f"      {c.what}")
            for f in fails:
                print(f"      FAIL {f}")
    good = sum(r["ok"] for r in rows)
    print(f"\n{good}/{len(rows)} features, {sum(r['passed'] for r in rows)}/{sum(r['total'] for r in rows)} checks (each under --jit and --interp)"
          + "".join(f"; {k} agrees on {v[0]}/{v[1]}" for k, v in peers.items() if v[1]))
    if a.json:
        os.makedirs(os.path.dirname(os.path.abspath(a.json)), exist_ok=True)
        with open(a.json, "w") as f:
            json.dump({"host": host, "features_passed": good, "features": len(rows), "peers": {k: v for k, v in peers.items() if v[1]}, "rows": rows}, f, indent=1, ensure_ascii=False)
            f.write("\n")
    return 0 if good == len(rows) else 1


def node_params(wasm, ti):
    """parameter types of type index ti, for modules whose preceding types are plain function types"""
    p = 8
    while wasm[p] != 1:  # section sizes before the type section are one byte in these probes
        p += 2 + wasm[p + 1]
    body = wasm[p + 1:]
    q = [0]

    def u():
        v = s = 0
        while True:
            b = body[q[0]]
            q[0] += 1
            v |= (b & 127) << s
            s += 7
            if b < 128:
                return v

    def valtype():
        b = body[q[0]:q[0] + 1]
        q[0] += 1
        if b in (b"\x63", b"\x64"):
            u()
        return b

    def comp():
        b = body[q[0]]
        q[0] += 1
        if b in (0x50, 0x4F):
            for _ in range(u()):
                u()
            return comp()
        if b == 0x4E:
            return [comp() for _ in range(u())][-1]
        if b == 0x5F:
            for _ in range(u()):
                valtype()
                q[0] += 1
            return []
        if b == 0x5E:
            valtype()
            q[0] += 1
            return []
        if b == 0x5D:
            u()
            return []
        ps = [valtype() for _ in range(u())]
        for _ in range(u()):
            valtype()
        return ps
    u()
    n = u()
    types = [comp() for _ in range(n)]
    return types[ti]


if __name__ == "__main__":
    sys.exit(main())
