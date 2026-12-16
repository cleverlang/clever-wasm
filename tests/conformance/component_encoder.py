"""A small WebAssembly Component Model binary encoder for tests/conformance/test_wasi_p2.py.

Written from the binary format specification, independently of src/component_model.clvr: it encodes
type expressions, sections and index spaces, and links a core module that imports `wasi:*`
functions into a component the way wit-component does (shim table + fixup module, because lowering
needs the memory of the very module that imports the lowered function).

Type expressions: a primitive name ("u8", "string", ...), the name of a type in scope, or
  ("list", T) ("option", T) ("result", T|None, T|None) ("tuple", T, ...)
  ("record", [(label, T)]) ("variant", [(label, T|None)]) ("enum", [label]) ("flags", [label])
  ("own", name) ("borrow", name) "resource" (only in an interface's type list)
"""

PRIMS = {"bool": 0x7F, "s8": 0x7E, "u8": 0x7D, "s16": 0x7C, "u16": 0x7B, "s32": 0x7A, "u32": 0x79, "s64": 0x78,
         "u64": 0x77, "f32": 0x76, "f64": 0x75, "char": 0x74, "string": 0x73}
FUNC, VALUE, TYPE, COMPONENT, INSTANCE = 1, 2, 3, 4, 5  # component sorts
CFUNC, CTABLE, CMEM, CGLOBAL = 0, 1, 2, 3               # core sorts
UTF8, UTF16, LATIN1 = 0, 1, 2


def uleb(n):
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        out.append(b | (0x80 if n else 0))
        if not n:
            return bytes(out)


def sleb(n):
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if (n == 0 and not b & 0x40) or (n == -1 and b & 0x40):
            out.append(b)
            return bytes(out)
        out.append(b | 0x80)


def name(s):
    b = s if isinstance(s, bytes) else s.encode()
    return uleb(len(b)) + b


def vec(items):
    return uleb(len(items)) + b"".join(items)


class Scope:
    """Type index space shared by components and instance types."""

    def __init__(self):
        self.ntypes = 0
        self.names = {}      # type name -> index
        self.exprs = {}      # type name -> expression (for flattening)

    def add_type(self, body):  # emits a type definition
        raise NotImplementedError

    def idx(self, n):
        return self.names[n]

    def val(self, t):
        """valtype bytes of an expression, defining anonymous types as needed."""
        if isinstance(t, str):
            return bytes([PRIMS[t]]) if t in PRIMS else sleb(self.names[t])
        return sleb(self.add_type(self.defn(t)))

    def opt(self, t):
        return b"\x00" if t is None else b"\x01" + self.val(t)

    def defn(self, t):
        if isinstance(t, str):
            return self.val(t)
        k, a = t[0], t[1:]
        if k == "list":
            return b"\x70" + self.val(a[0])
        if k == "option":
            return b"\x6b" + self.val(a[0])
        if k == "result":
            return b"\x6a" + self.opt(a[0]) + self.opt(a[1])
        if k == "tuple":
            return b"\x6f" + vec([self.val(x) for x in a])
        if k == "record":
            return b"\x72" + vec([name(l) + self.val(x) for l, x in a[0]])
        if k == "variant":
            return b"\x71" + vec([name(l) + self.opt(x) + b"\x00" for l, x in a[0]])
        if k in ("enum", "flags"):
            return (b"\x6d" if k == "enum" else b"\x6e") + vec([name(l) for l in a[0]])
        if k in ("own", "borrow"):
            return (b"\x69" if k == "own" else b"\x68") + uleb(self.names[a[0]])
        raise ValueError(t)

    def func_type(self, params, result=None):
        ps = [name(l) + self.val(t) for l, t in params]
        r = b"\x01\x00" if result is None else b"\x00" + self.val(result)
        return self.add_type(b"\x40" + vec(ps) + r)


class InstanceType(Scope):
    def __init__(self, depth=1):
        super().__init__()
        self.decls = []

    def add_type(self, body):
        self.decls.append(b"\x01" + body)
        self.ntypes += 1
        return self.ntypes - 1

    def outer_type(self, n, idx, expr=None):
        """alias of a type of the enclosing component, re-exported under its name"""
        self.decls.append(b"\x02\x03\x02\x01" + uleb(idx))
        self.ntypes += 1
        self.export_type(n, self.ntypes - 1, expr)

    def export_type(self, n, idx, expr=None):
        self.decls.append(b"\x04\x00" + name(n) + b"\x03\x00" + uleb(idx))
        self.names[n] = self.ntypes
        self.exprs[n] = expr
        self.ntypes += 1

    def define(self, n, t):
        if t == "resource":
            self.decls.append(b"\x04\x00" + name(n) + b"\x03\x01")
            self.names[n] = self.ntypes
            self.exprs[n] = t
            self.ntypes += 1
        else:
            self.export_type(n, self.add_type(self.defn(t)), t)

    def func(self, n, params, result=None):
        t = self.func_type(params, result)
        self.decls.append(b"\x04\x00" + name(n) + b"\x01" + uleb(t))

    def encode(self):
        return b"\x42" + vec(self.decls)


class Component(Scope):
    def __init__(self):
        super().__init__()
        self.body = bytearray(b"\0asm\x0d\x00\x01\x00")
        self.n = {}

    def _new(self, space):
        i = self.n.get(space, 0)
        self.n[space] = i + 1
        return i

    def section(self, sid, body):
        self.body += bytes([sid]) + uleb(len(body)) + body

    def encode(self):
        return bytes(self.body)

    # core
    def core_module(self, wasm):
        self.section(1, wasm)
        return self._new("cmodule")

    def core_instance(self, module, args=()):
        self.section(2, vec([b"\x00" + uleb(module) + vec([name(n) + b"\x12" + uleb(i) for n, i in args])]))
        return self._new("cinstance")

    def core_exports(self, items):
        self.section(2, vec([b"\x01" + vec([name(n) + bytes([s]) + uleb(i) for n, s, i in items])]))
        return self._new("cinstance")

    def core_alias(self, inst, n, sort=CFUNC):
        self.section(6, vec([b"\x00" + bytes([sort]) + b"\x01" + uleb(inst) + name(n)]))
        return self._new(("core", sort))

    # types
    def add_type(self, body):
        self.section(7, vec([body]))
        self.ntypes += 1
        return self.ntypes - 1

    def resource(self, n, dtor=None):
        i = self.add_type(b"\x3f\x7f" + (b"\x00" if dtor is None else b"\x01" + uleb(dtor)))
        self.names[n] = i
        self.exprs[n] = "resource"
        return i

    def define(self, n, t):
        """A named value type, exported so that exported functions may use it."""
        i = self.add_type(self.defn(t))
        self.names[n] = self.export(n, TYPE, i)
        self.exprs[n] = t
        return self.names[n]

    # component-level
    def alias(self, inst, n, sort):
        self.section(6, vec([bytes([sort]) + b"\x00" + uleb(inst) + name(n)]))
        if sort == TYPE:
            self.ntypes += 1
            return self.ntypes - 1
        return self._new(sort)

    def component(self, c):
        self.section(4, c.encode() if isinstance(c, Component) else c)
        return self._new(COMPONENT)

    def instantiate(self, comp, args=()):
        self.section(5, vec([b"\x00" + uleb(comp) + vec([name(n) + bytes([s]) + uleb(i) for n, s, i in args])]))
        return self._new(INSTANCE)

    def instance_exports(self, items):
        self.section(5, vec([b"\x01" + vec([b"\x00" + name(n) + bytes([s]) + uleb(i) for n, s, i in items])]))
        return self._new(INSTANCE)

    def import_(self, n, sort, desc):
        self.section(10, vec([b"\x00" + name(n) + desc]))
        if sort == TYPE:
            self.ntypes += 1
            return self.ntypes - 1
        return self._new(sort)

    def import_func(self, n, ftype):
        return self.import_(n, FUNC, b"\x01" + uleb(ftype))

    def import_instance(self, n, itype):
        return self.import_(n, INSTANCE, b"\x05" + uleb(self.add_type(itype.encode())))

    def export(self, n, sort, idx, desc=None):
        """desc: optional type ascription, e.g. b"\x01" + uleb(func type)"""
        self.section(11, vec([b"\x00" + name(n) + bytes([sort]) + uleb(idx) + (b"\x00" if desc is None else b"\x01" + desc)]))
        if sort == TYPE:
            self.ntypes += 1
            return self.ntypes - 1
        return self._new(sort)

    @staticmethod
    def opts(mem=None, realloc=None, post=None, enc=None):
        o = []
        if enc is not None:
            o.append(bytes([enc]))
        if mem is not None:
            o.append(b"\x03" + uleb(mem))
        if realloc is not None:
            o.append(b"\x04" + uleb(realloc))
        if post is not None:
            o.append(b"\x05" + uleb(post))
        return vec(o)

    def lift(self, core, ftype, **kw):
        self.section(8, vec([b"\x00\x00" + uleb(core) + self.opts(**kw) + uleb(ftype)]))
        return self._new(FUNC)

    def lower(self, func, **kw):
        self.section(8, vec([b"\x01\x00" + uleb(func) + self.opts(**kw)]))
        return self._new(("core", CFUNC))

    def canon_resource(self, op, t):
        self.section(8, vec([bytes([{"new": 2, "drop": 3, "rep": 4}[op]]) + uleb(t)]))
        return self._new(("core", CFUNC))

    def start(self, func):
        self.section(9, uleb(func) + b"\x00\x00")


# ---- flattening (Canonical ABI `flatten_functype`) ----
def flatten(t, names):
    if t is None:
        return []
    if isinstance(t, str) and t not in PRIMS:
        t = names[t]
        assert t != "resource"
        return flatten(t, names)
    if isinstance(t, str):
        return {"u64": ["i64"], "s64": ["i64"], "f32": ["f32"], "f64": ["f64"], "string": ["i32", "i32"]}.get(t, ["i32"])
    k, a = t[0], t[1:]
    if k == "list":
        return ["i32", "i32"]
    if k == "tuple":
        return [f for x in a for f in flatten(x, names)]
    if k == "record":
        return [f for _, x in a[0] for f in flatten(x, names)]
    if k in ("option", "result", "variant"):
        cases = [None, a[0]] if k == "option" else list(a) if k == "result" else [x for _, x in a[0]]
        out = []
        for c in cases:
            for i, f in enumerate(flatten(c, names)):
                if i == len(out):
                    out.append(f)
                elif out[i] != f:
                    out[i] = "i32" if {out[i], f} == {"i32", "f32"} else "i64"
        return ["i32"] + out
    return ["i32"]  # enum, flags (<= 32 labels), own, borrow


def has_pointer(t, names):
    if t is None or (isinstance(t, str) and t in PRIMS):
        return t == "string"
    if isinstance(t, str):
        return names[t] != "resource" and has_pointer(names[t], names)
    k, a = t[0], t[1:]
    if k == "list":
        return True
    if k in ("option", "result", "tuple"):
        return any(has_pointer(x, names) for x in a)
    if k in ("record", "variant"):
        return any(has_pointer(x, names) for _, x in a[0])
    return False


def lowered_sig(params, result, names):
    """(core params, core results, needs memory, needs realloc) of canon lower"""
    p = [f for _, t in params for f in flatten(t, names)]
    r = flatten(result, names)
    spill = len(p) > 16
    mem = spill or len(r) > 1 or any(has_pointer(t, names) for _, t in params) or has_pointer(result, names)
    p = ["i32"] if spill else p
    if len(r) > 1:
        p, r = p + ["i32"], []
    return p, r, mem, has_pointer(result, names)


# ---- WASI interfaces used by the guests ----
def method(r, n, params=(), result=None):
    return f"[method]{r}.{n}", ([("self", ("borrow", r))] + list(params), result)


SE = "stream-error"
EC = "error-code"
PATH = [("path-flags", "path-flags"), ("path", "string")]
INTERFACES = {
    "wasi:io/error": ([], [("error", "resource")], dict([method("error", "to-debug-string", [], "string")])),
    "wasi:io/poll": ([], [("pollable", "resource")], dict([
        method("pollable", "ready", [], "bool"), method("pollable", "block"),
        ("poll", ([("in", ("list", ("borrow", "pollable")))], ("list", "u32")))])),
    "wasi:io/streams": ([("wasi:io/error", "error"), ("wasi:io/poll", "pollable")], [
        (SE, ("variant", [("last-operation-failed", ("own", "error")), ("closed", None)])),
        ("input-stream", "resource"), ("output-stream", "resource")], dict(
        [method("input-stream", n, [("len", "u64")], ("result", ("list", "u8"), SE)) for n in ("read", "blocking-read")] +
        [method("input-stream", n, [("len", "u64")], ("result", "u64", SE)) for n in ("skip", "blocking-skip")] +
        [method(r, "subscribe", [], ("own", "pollable")) for r in ("input-stream", "output-stream")] +
        [method("output-stream", "check-write", [], ("result", "u64", SE))] +
        [method("output-stream", n, [("contents", ("list", "u8"))], ("result", None, SE)) for n in ("write", "blocking-write-and-flush")] +
        [method("output-stream", n, [], ("result", None, SE)) for n in ("flush", "blocking-flush")] +
        [method("output-stream", n, [("len", "u64")], ("result", None, SE)) for n in ("write-zeroes", "blocking-write-zeroes-and-flush")] +
        [method("output-stream", n, [("src", ("borrow", "input-stream")), ("len", "u64")], ("result", "u64", SE)) for n in ("splice", "blocking-splice")])),
    "wasi:clocks/monotonic-clock": ([("wasi:io/poll", "pollable")], [("instant", "u64"), ("duration", "u64")], {
        "now": ([], "instant"), "resolution": ([], "duration"),
        "subscribe-instant": ([("when", "instant")], ("own", "pollable")),
        "subscribe-duration": ([("when", "duration")], ("own", "pollable"))}),
    "wasi:clocks/wall-clock": ([], [("datetime", ("record", [("seconds", "u64"), ("nanoseconds", "u32")]))], {
        "now": ([], "datetime"), "resolution": ([], "datetime")}),
    "wasi:random/random": ([], [], {"get-random-bytes": ([("len", "u64")], ("list", "u8")), "get-random-u64": ([], "u64")}),
    "wasi:random/insecure": ([], [], {"get-insecure-random-bytes": ([("len", "u64")], ("list", "u8")), "get-insecure-random-u64": ([], "u64")}),
    "wasi:random/insecure-seed": ([], [], {"insecure-seed": ([], ("tuple", "u64", "u64"))}),
    "wasi:cli/environment": ([], [], {
        "get-environment": ([], ("list", ("tuple", "string", "string"))), "get-arguments": ([], ("list", "string")),
        "initial-cwd": ([], ("option", "string"))}),
    "wasi:cli/exit": ([], [], {"exit": ([("status", ("result", None, None))], None), "exit-with-code": ([("status-code", "u8")], None)}),
    "wasi:cli/stdin": ([("wasi:io/streams", "input-stream")], [], {"get-stdin": ([], ("own", "input-stream"))}),
    "wasi:cli/stdout": ([("wasi:io/streams", "output-stream")], [], {"get-stdout": ([], ("own", "output-stream"))}),
    "wasi:cli/stderr": ([("wasi:io/streams", "output-stream")], [], {"get-stderr": ([], ("own", "output-stream"))}),
    "wasi:cli/terminal-output": ([], [("terminal-output", "resource")], {}),
    "wasi:cli/terminal-stdout": ([("wasi:cli/terminal-output", "terminal-output")], [], {
        "get-terminal-stdout": ([], ("option", ("own", "terminal-output")))}),
    "wasi:filesystem/types": ([("wasi:io/streams", "input-stream"), ("wasi:io/streams", "output-stream"), ("wasi:io/error", "error"),
                               ("wasi:clocks/wall-clock", "datetime")], [
        ("filesize", "u64"),
        ("descriptor-type", ("enum", "unknown block-device character-device directory fifo symbolic-link regular-file socket".split())),
        ("descriptor-flags", ("flags", "read write file-integrity-sync data-integrity-sync requested-write-sync mutate-directory".split())),
        ("link-count", "u64"),
        ("descriptor-stat", ("record", [("type", "descriptor-type"), ("link-count", "link-count"), ("size", "filesize"),
                                        ("data-access-timestamp", ("option", "datetime")), ("data-modification-timestamp", ("option", "datetime")),
                                        ("status-change-timestamp", ("option", "datetime"))])),
        ("path-flags", ("flags", ["symlink-follow"])),
        ("open-flags", ("flags", ["create", "directory", "exclusive", "truncate"])),
        ("new-timestamp", ("variant", [("no-change", None), ("now", None), ("timestamp", "datetime")])),
        ("directory-entry", ("record", [("type", "descriptor-type"), ("name", "string")])),
        (EC, ("enum", ("access would-block already bad-descriptor busy deadlock quota exist file-too-large illegal-byte-sequence "
                       "in-progress interrupted invalid io is-directory loop too-many-links message-size name-too-long no-device "
                       "no-entry no-lock insufficient-memory insufficient-space not-directory not-empty not-recoverable unsupported "
                       "no-tty no-such-device overflow not-permitted pipe read-only invalid-seek text-file-busy cross-device").split())),
        ("advice", ("enum", "normal sequential random will-need dont-need no-reuse".split())),
        ("metadata-hash-value", ("record", [("lower", "u64"), ("upper", "u64")])),
        ("descriptor", "resource"), ("directory-entry-stream", "resource")], dict([
            method("directory-entry-stream", "read-directory-entry", [], ("result", ("option", "directory-entry"), EC)),
            method("descriptor", "read-via-stream", [("offset", "filesize")], ("result", ("own", "input-stream"), EC)),
            method("descriptor", "write-via-stream", [("offset", "filesize")], ("result", ("own", "output-stream"), EC)),
            method("descriptor", "append-via-stream", [], ("result", ("own", "output-stream"), EC)),
            method("descriptor", "advise", [("offset", "filesize"), ("length", "filesize"), ("advice", "advice")], ("result", None, EC)),
            method("descriptor", "sync-data", [], ("result", None, EC)),
            method("descriptor", "get-flags", [], ("result", "descriptor-flags", EC)),
            method("descriptor", "get-type", [], ("result", "descriptor-type", EC)),
            method("descriptor", "set-size", [("size", "filesize")], ("result", None, EC)),
            method("descriptor", "set-times", [("data-access-timestamp", "new-timestamp"), ("data-modification-timestamp", "new-timestamp")], ("result", None, EC)),
            method("descriptor", "read", [("length", "filesize"), ("offset", "filesize")], ("result", ("tuple", ("list", "u8"), "bool"), EC)),
            method("descriptor", "write", [("buffer", ("list", "u8")), ("offset", "filesize")], ("result", "filesize", EC)),
            method("descriptor", "read-directory", [], ("result", ("own", "directory-entry-stream"), EC)),
            method("descriptor", "sync", [], ("result", None, EC)),
            method("descriptor", "create-directory-at", [("path", "string")], ("result", None, EC)),
            method("descriptor", "stat", [], ("result", "descriptor-stat", EC)),
            method("descriptor", "stat-at", PATH, ("result", "descriptor-stat", EC)),
            method("descriptor", "set-times-at", PATH + [("data-access-timestamp", "new-timestamp"), ("data-modification-timestamp", "new-timestamp")], ("result", None, EC)),
            method("descriptor", "link-at", [("old-path-flags", "path-flags"), ("old-path", "string"), ("new-descriptor", ("borrow", "descriptor")), ("new-path", "string")], ("result", None, EC)),
            method("descriptor", "open-at", PATH + [("open-flags", "open-flags"), ("flags", "descriptor-flags")], ("result", ("own", "descriptor"), EC)),
            method("descriptor", "readlink-at", [("path", "string")], ("result", "string", EC)),
            method("descriptor", "remove-directory-at", [("path", "string")], ("result", None, EC)),
            method("descriptor", "rename-at", [("old-path", "string"), ("new-descriptor", ("borrow", "descriptor")), ("new-path", "string")], ("result", None, EC)),
            method("descriptor", "symlink-at", [("old-path", "string"), ("new-path", "string")], ("result", None, EC)),
            method("descriptor", "unlink-file-at", [("path", "string")], ("result", None, EC)),
            method("descriptor", "is-same-object", [("other", ("borrow", "descriptor"))], "bool"),
            method("descriptor", "metadata-hash", [], ("result", "metadata-hash-value", EC)),
            method("descriptor", "metadata-hash-at", PATH, ("result", "metadata-hash-value", EC)),
            ("filesystem-error-code", ([("err", ("borrow", "error"))], ("option", EC)))])),
    "wasi:filesystem/preopens": ([("wasi:filesystem/types", "descriptor")], [], {
        "get-directories": ([], ("list", ("tuple", ("own", "descriptor"), "string")))}),
    "wasi:sockets/network": ([], [("network", "resource"), (EC, ("enum", (
        "unknown access-denied not-supported invalid-argument out-of-memory timeout concurrency-conflict not-in-progress would-block "
        "invalid-state new-socket-limit address-not-bindable address-in-use remote-unreachable connection-refused connection-reset "
        "connection-aborted datagram-too-large name-unresolvable temporary-resolver-failure permanent-resolver-failure").split())),
        ("ip-address-family", ("enum", ["ipv4", "ipv6"]))], {}),
    "wasi:sockets/tcp": ([], [("tcp-socket", "resource")], {}),
    "wasi:sockets/tcp-create-socket": ([("wasi:sockets/network", EC), ("wasi:sockets/network", "ip-address-family"), ("wasi:sockets/tcp", "tcp-socket")], [], {
        "create-tcp-socket": ([("address-family", "ip-address-family")], ("result", ("own", "tcp-socket"), EC))}),
}


# ---- core module inspection ----
class Reader:
    def __init__(self, b):
        self.b, self.p = b, 0

    def u8(self):
        self.p += 1
        return self.b[self.p - 1]

    def u32(self):
        v = s = 0
        while True:
            b = self.u8()
            v |= (b & 0x7F) << s
            s += 7
            if not b & 0x80:
                return v

    def take(self, n):
        self.p += n
        return self.b[self.p - n:self.p]

    def str(self):
        return self.take(self.u32()).decode()


def core_func_imports(wasm):
    """[(module, name)] of the function imports of a core module"""
    r, out = Reader(wasm), []
    r.take(8)
    while r.p < len(wasm):
        sid, size = r.u8(), r.u32()
        body = Reader(r.take(size))
        if sid == 2:
            for _ in range(body.u32()):
                m, n, kind = body.str(), body.str(), body.u8()
                assert kind == 0, "guests may only import functions"
                body.u32()
                out.append((m, n))
    return out


class WasiImports:
    """Imports the interfaces a component needs, each with only the functions asked for."""

    def __init__(self, comp, version, wanted):
        self.c, self.version, self.inst, self.types = comp, version, {}, {}
        self.wanted = {}
        for m, n in wanted:
            self.wanted.setdefault(m, set()).add(n)
        for iface in INTERFACES:  # dictionary order: dependencies first
            if iface in self.wanted:
                self.need(iface)

    def need(self, iface):
        if iface in self.inst:
            return
        uses, types, funcs = INTERFACES[iface]
        it = InstanceType()
        for dep, n in uses:
            self.need(dep)
            idx, expr = self.type(dep, n)
            it.outer_type(n, idx, expr)
        for n, t in types:
            it.define(n, t)
        for n, (params, result) in funcs.items():
            if n in self.wanted.get(iface, ()):
                it.func(n, params, result)
        self.inst[iface] = self.c.import_instance(f"{iface}@{self.version}", it)
        self.types[iface] = it

    def exprs(self, iface):
        """name -> expression for everything visible in an interface"""
        out = {}
        for dep, n in INTERFACES[iface][0]:
            e = self.exprs(dep)
            out.update({k: v for k, v in e.items() if k not in out})
        out.update(dict(INTERFACES[iface][1]))
        return out

    def type(self, iface, n):
        key = (iface, n)
        if key not in self.types:
            self.types[key] = self.c.alias(self.inst[iface], n, TYPE)
        return self.types[key], self.exprs(iface)[n]


def command_component(core, wat2wasm, version="0.2.0", run_version=None, enc=None, run_export="run"):
    """Links a core module (exports memory, cabi_realloc, run: [] -> [i32]) into a wasi:cli command."""
    c = Component()
    imports = [(m.split("@")[0], n) for m, n in core_func_imports(core)]
    raw = core_func_imports(core)
    w = WasiImports(c, version, imports)
    plan = []  # (module, name, core sig, needs memory, needs realloc)
    for iface, n in imports:
        if n.startswith("[resource-drop]"):
            plan.append((iface, n, (["i32"], []), False, False))
        else:
            params, result = INTERFACES[iface][2][n]
            p, r, mem, re = lowered_sig(params, result, w.exprs(iface))
            plan.append((iface, n, (p, r), mem, re))
    late = [i for i, x in enumerate(plan) if x[3]]

    def sig(s):
        return "".join(f" (param {t})" for t in s[0]) + "".join(f" (result {t})" for t in s[1])
    shim = "(module (table (export \"t\") %d %d funcref)\n" % (len(late), len(late))
    fix = "(module (import \"\" \"t\" (table %d %d funcref))\n" % (len(late), len(late))
    for k, i in enumerate(late):
        s = plan[i][2]
        shim += "(func (export \"%d\")%s %s (call_indirect%s (i32.const %d)))\n" % (
            k, sig(s), " ".join(f"(local.get {j})" for j in range(len(s[0]))), sig(s), k)
        fix += "(import \"\" \"%d\" (func $f%d%s))\n" % (k, k, sig(s))
    shim += ")"
    fix += "(elem (i32.const 0) func %s))" % " ".join(f"$f{k}" for k in range(len(late)))
    m = c.core_module(core)
    funcs = {}
    if late:
        # imports must precede the table import's use; wat2wasm wants all imports first
        si = c.core_instance(c.core_module(wat2wasm("shim", shim)))
        for k, i in enumerate(late):
            funcs[i] = c.core_alias(si, str(k))
    for i, (iface, n, _, mem, _) in enumerate(plan):
        if mem:
            continue
        if n.startswith("[resource-drop]"):
            funcs[i] = c.canon_resource("drop", w.type(iface, n[len("[resource-drop]"):])[0])
        else:
            funcs[i] = c.lower(c.alias(w.inst[iface], n, FUNC))
    by_module = {}
    for i, (mod, n) in enumerate(raw):
        by_module.setdefault(mod, []).append((n, CFUNC, funcs[i]))
    args = [(mod, c.core_exports(items)) for mod, items in by_module.items()]
    main = c.core_instance(m, args)
    if late:
        memory = c.core_alias(main, "memory", CMEM)
        realloc = c.core_alias(main, "cabi_realloc")
        items = [("t", CTABLE, c.core_alias(si, "t", CTABLE))]
        for k, i in enumerate(late):
            iface, n = plan[i][0], plan[i][1]
            f = c.alias(w.inst[iface], n, FUNC)
            items.append((str(k), CFUNC, c.lower(f, mem=memory, realloc=realloc if plan[i][4] else None, enc=enc)))
        c.core_instance(c.core_module(wat2wasm("fixup", fix)), [("", c.core_exports(items))])
    run = c.lift(c.core_alias(main, run_export), c.func_type([], ("result", None, None)))
    c.export(f"wasi:cli/run@{run_version or version}", INSTANCE, c.instance_exports([("run", FUNC, run)]))
    return c.encode()
