"""Adversarial modules of the specialize_host group (run_jit_diff.py): pure leaves entered by the
host, imports called from loops, traps and re-entry from imports, callees with constant arguments,
and functions with a single call site, whose bodies move into their caller.

The host functions are those of jit/jit_test_host.h."""
import random

M32 = (1 << 32) - 1
M64 = (1 << 64) - 1

# One module name each: wat2wasm groups imports of one module in the compact encoding, which
# the loader rejects.
IMPORTS = {
    "mix32": "(import \"mix32\" \"mix32\" (func $mix32 {0} (result i32)))",
    "mix64": "(import \"mix64\" \"mix64\" (func $mix64 {1} (result i64)))",
    "check": "(import \"check\" \"check\" (func $check (param i32)))",
    "poke": "(import \"poke\" \"poke\" (func $poke (param i32 i32)))",
    "again": "(import \"again\" \"again\" (func $again (param i32) (result i32)))",
    "many": "(import \"many\" \"many\" (func $many (param i64) (result i64 i64 i32)))",
}


def imports(mix32="(param i32)", mix64="(param i64)"):
    return "\n".join(v.format(mix32, mix64) for v in IMPORTS.values())


def leaves():
    """Pure leaves with 0 to 5 arguments of both widths, and near misses that are not pure."""
    bodies = {"i32": ("i32.const 7", lambda k, t: f"local.get {k}" + (" i32.wrap_i64" if t == "i64" else "") +
                      " i32.add i32.const 5 i32.rotl"),
              "i64": ("i64.const 7", lambda k, t: f"local.get {k}" + (" i64.extend_i32_s" if t == "i32" else "") +
                      " i64.xor i64.const 0x9e3779b97f4a7c15 i64.mul")}
    funcs, calls = [], []
    for n in range(6):
        for pattern in range(1 << min(n, 3)):
            ps = ["i64" if pattern >> (k % 3) & 1 else "i32" for k in range(n)]
            for rt, (init, step) in bodies.items():
                name = f"leaf{n}_{pattern}_{rt}"
                funcs.append(f'(func (export "{name}") (param {" ".join(ps)}) (result {rt}) {init} '
                             + " ".join(step(k, t) for k, t in enumerate(ps)) + ")")
                for seed in range(4):
                    # The last vector has dirty high halves in i32 arguments.
                    args = [((seed + 1) * 0x0123456789abcdef * (k + 3)) & (M64 if t == "i64" or seed == 3 else M32)
                            for k, t in enumerate(ps)]
                    calls.append((name, args, "ok"))
    funcs.append('''(func (export "loopleaf") (param i32 i64) (result i64)
      loop local.get 1 i64.const 3 i64.mul local.get 0 i64.extend_i32_u i64.add local.set 1
        local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0 end local.get 1)
    (func (export "divleaf") (param i32 i32) (result i32) local.get 0 local.get 1 i32.div_s)
    (func (export "memleaf") (param i32) (result i32) local.get 0 i32.load)
    (func (export "gleaf") (param i32) (result i32) global.get 0 local.get 0 i32.add)
    (func (export "gsleaf") (param i32) (result i32) local.get 0 global.set 0 local.get 0)
    (func (export "void") (param i32))
    (func (export "two") (param i32) (result i32 i32) local.get 0 local.get 0 i32.const 1 i32.add)
    (func (export "fleaf") (param f64) (result f64) local.get 0 local.get 0 f64.add)
    (func (export "select") (param i64 i64 i32) (result i64) local.get 0 local.get 1 local.get 2 select)
    (func (export "extend") (param i32 i32) (result i64) local.get 0 i64.extend_i32_u i64.const 3 i64.mul local.get 1 i64.extend_i32_u i64.add)
    (func (export "second") (param i32 i32) (result i32) local.get 1)
    (func (export "compare") (param i64 i32 i32) (result i32) local.get 0 local.get 1 i64.extend_i32_u i64.lt_u local.get 2 i32.add)
    (func (export "unreach") (param i32) (result i32) local.get 0 if unreachable end local.get 0)''')
    calls += [("loopleaf", [n, 9], "ok") for n in (1, 2, 1000)]
    calls += [("divleaf", a, e) for a, e in (([7, 2], "ok"), ([7, 0], "trap"), ([1 << 31, M32], "trap"), ([1 << 40, 3], None))]
    calls += [("memleaf", [a], e) for a, e in ((0, "ok"), (65532, "ok"), (65533, "trap"), (M32, "trap"), (1 << 33, None))]
    calls += [(f, [x], None) for f in ("gleaf", "gsleaf", "void", "two", "unreach") for x in (0, 1, M32, 1 << 32)]
    calls += [(f, [x, y, 4][:n], None) for f, n in (("extend", 2), ("second", 2), ("compare", 3)) for x in (0, 5, 1 << 32)
              for y in (0, 9, M32, 1 << 32, M64 - 2)]
    calls += [("fleaf", [x], "ok") for x in (0, 0x3ff8000000000000, 0xc0091eb851eb851f)]
    calls += [("select", [1, M64, c], None) for c in (0, 1, M32, 1 << 32)]
    return f"(module (memory 1) (global (mut i32) (i32.const 5)) {' '.join(funcs)})", calls


def host_loops(np):
    """Imports called in loops with np arguments, with values live across the call, a pinned global,
    traps at a chosen iteration, dead and multiple results, and the same calls outside a loop."""
    t32 = ["i32"] * np
    t64 = [("i64", "i32", "f64", "f32")[k & 3] for k in range(np)]
    conv = {"i32": "", "i64": " i64.extend_i32_s", "f64": " f64.convert_i32_s", "f32": " f32.convert_i32_u"}
    a32 = " ".join(f"local.get 1 i32.const {k * 77 + 1} i32.add" for k in range(np))
    a64 = " ".join(f"local.get 1 i32.const {k + 1} i32.mul{conv[t]}" for k, t in enumerate(t64))
    keep = " ".join(f"local.get 1 i32.const {k * 13 + 3} i32.xor local.set {k + 4}" for k in range(12))
    use = " ".join(f"local.get {k + 4} i32.add" for k in range(12))
    wat = f'''(module {imports(f"(param {' '.join(t32)})" if np else "", f"(param {' '.join(t64)})" if np else "")}
      (memory 1) (global $g (mut i32) (i32.const 1)) (global $h (mut i64) (i64.const 3))
      (func (export "loop32") (param i32 i32) (result i32)
        loop {a32} call $mix32 local.get 1 i32.add local.set 1
          local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0 end local.get 1)
      (func (export "loop64") (param i32 i32) (result i64) (local i64)
        loop {a64} call $mix64 local.get 2 i64.xor local.tee 2 i32.wrap_i64 local.set 1
          local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0 end local.get 2)
      (func (export "dead") (param i32 i32) (result i32)
        loop {a32} call $mix32 drop local.get 1 i32.const 3 i32.mul local.set 1
          local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0 end local.get 1)
      (func (export "pressure") (param i32 i32) (result i32) (local i32 i32 {"i32 " * 12}) {keep}
        loop {a32} call $mix32 {use} local.set 1 {keep}
          global.get $g local.get 1 i32.add global.set $g
          local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0 end local.get 1 {use})
      (func (export "straight") (param i32 i32) (result i32) {a32} call $mix32)
      (func (export "pinned") (param i32 i32) (result i32)
        loop global.get $g local.get 0 i32.add global.set $g
          local.get 0 i32.const 4 i32.mul global.get $g call $poke
          global.get $g local.get 1 i32.add local.set 1
          local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0 end local.get 1)
      (func (export "bump") (param i32 i32) (result i32)
        global.get $g i32.const 3 i32.mul global.set $g global.get $g local.get 1 i32.xor global.set $g
        loop local.get 0 i32.const 4 i32.mul local.get 1 call $poke
          global.get $g local.get 1 i32.add local.tee 1 global.set $g
          local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0 end global.get $g)
      (func (export "trapat") (param i32 i32) (result i32)
        loop local.get 0 i32.const 2 i32.shl local.get 0 i32.store
          global.get $g i32.const 7 i32.add global.set $g
          i32.const 0 i32.const 9 local.get 0 local.get 1 i32.eq select i32.const 9 i32.xor call $check
          local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0 end i32.const 1)
      (func (export "grow") (param i32 i32) (result i32)
        loop local.get 1 local.get 0 call $poke
          local.get 0 i32.const 3 i32.eq if i32.const 1 memory.grow drop end
          memory.size local.get 1 i32.add i32.const 16 i32.shl i32.const 4 i32.sub i32.load local.get 1 i32.add local.set 1
          local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0 end local.get 1)
      (func (export "results") (param i32 i64) (result i64) (local i64 i64 i32)
        loop local.get 1 call $many local.set 4 local.set 3 local.tee 2
          local.get 3 i64.rotl local.get 4 i64.extend_i32_u i64.add local.set 1
          local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0 end local.get 1)
      (func (export "somedead") (param i32 i64) (result i64) (local i64)
        loop local.get 1 call $many drop local.set 1 drop
          local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0 end local.get 1))'''
    calls = [(f, [n, x], "ok") for f in ("loop32", "loop64", "dead", "pressure", "straight", "pinned", "bump", "results", "somedead")
             for n in (1, 2, 17) for x in (0, 1, 0x80000000, M32)]
    calls += [("trapat", [n, at], "trap" if 1 <= at <= n else "ok") for n in (1, 6) for at in (0, 1, 3, 6, 9)]
    calls += [("grow", [n, 0], None) for n in (1, 3, 5)]
    return wat, calls


def host_limits():
    """Imports called from loops at every remaining frame and value count near both stack limits."""
    funcs, calls = [], []
    for name, locs in (("frames", 0), ("values", 40), ("wide", 200)):
        funcs.append(f'''(func ${name} (export "{name}") (param i32 i32) (result i32) (local {"i64 " * locs})
          local.get 0 i32.eqz if (result i32)
            loop local.get 1 call $mix32 local.get 1 i32.add local.set 1
              i32.const 64 local.get 1 i32.store
              local.get 1 i32.const 7 i32.and br_if 0 end local.get 1
          else local.get 0 i32.const 1 i32.sub local.get 1 call ${name} i32.const 1 i32.add end)
        (func (export "{name}_once") (param i32 i32) (result i32) local.get 0 local.get 1 call ${name}_mid)
        (func ${name}_mid (param i32 i32) (result i32) (local {"i64 " * (locs // 2)})
          local.get 0 i32.eqz if (result i32)
            loop local.get 1 call $mix32 local.tee 1 i32.const 3 i32.and br_if 0 end
            local.get 1 call $check local.get 1
          else local.get 0 i32.const 1 i32.sub local.get 1 call ${name} end)''')
        near = {0: range(1012, 1028), 40: range(376, 402), 200: range(76, 84)}[locs]
        calls += [(f, [n, 5], None) for f in (name, name + "_once") for n in (0, 1, *near, 5000)]
    # A caller too large to be inlined and without inlined callees of its own: its guard alone
    # covers the import. Reached at each depth through small and through large frames.
    big = " ".join(f"local.get 1 i32.const {k * 2 + 3} i32.mul local.set 1" for k in range(70))
    for name, imp, locs in (("one", "mix32", 0), ("three", "many", 0), ("tall", "mix32", 60)):
        call = "local.get 1 call $mix32 local.set 1" if imp == "mix32" else \
               "local.get 1 i64.extend_i32_u call $many local.set 1 i64.xor i32.wrap_i64 local.get 1 i32.add local.set 1"
        funcs.append(f'''(func $big_{name} (export "big_{name}") (param i32 i32) (result i32) (local {"i64 " * locs}) {big}
          i32.const 3 local.set 0 loop {call} local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0 end local.get 1)
        (func $down_{name} (export "down_{name}") (param i32 i32) (result i32) (local {"i64 " * locs}) {big}
          local.get 0 i32.eqz if (result i32) local.get 0 local.get 1 call $big_{name}
          else local.get 0 i32.const 1 i32.and if (result i32) i32.const 1 local.get 1 call $big_{name} else i32.const 0 end
            drop local.get 0 i32.const 1 i32.sub local.get 1 call $down_{name} end)''')
        near = range(1016, 1028) if not locs else range(252, 266)
        calls += [(f"down_{name}", [n, 5], None) for n in (0, 1, 2, *near)]
    return f"(module {imports()} (memory 1) {' '.join(funcs)})", calls


def reentry():
    """again(n) re-enters the instance from a host call, in and out of loops, with live values,
    memory and globals on both sides. A nested trap, and a trap after a nested return, both
    leave through the right frame."""
    live = " ".join(f"local.get 0 i32.const {k + 5} i32.mul local.set {k + 2}" for k in range(10))
    use = " ".join(f"local.get {k + 2} i32.add" for k in range(10))
    wat = f'''(module {imports()} (memory 1) (global $g (mut i32) (i32.const 1))
      (func $leaf (export "leaf") (param i32) (result i32) local.get 0 i32.const 3 i32.mul i32.const 1 i32.add)
      (func $again (export "again") (param i32) (result i32) (local i32 {"i32 " * 10})
        {live}
        global.get $g local.get 0 i32.add global.set $g
        local.get 0 i32.const 0xff i32.and i32.eqz if
          local.get 0 i32.const 0x100 i32.and if unreachable end
          local.get 0 i32.const 0x200 i32.and if i32.const -1 i32.load drop end
          i32.const 11 return end
        i32.const 3 local.set 1
        loop
          local.get 1 i32.const 2 i32.eq if
            local.get 0 i32.const 1 i32.sub call $again_host i32.const 16 local.get 0 i32.add i32.load i32.add global.get $g i32.add
            global.set $g end
          local.get 0 i32.const 4 i32.mul global.get $g i32.store
          local.get 1 i32.const 1 i32.sub local.tee 1 br_if 0 end
        local.get 0 i32.const 0x400 i32.and if i32.const 1 i32.const 0 i32.div_u drop end
        global.get $g {use})
      (func $again_host (param i32) (result i32) local.get 0 call $again)
      (func (export "direct") (param i32) (result i32) local.get 0 call $again local.get 0 i32.add)
      (func (export "outer") (param i32) (result i32) (local i32)
        loop local.get 0 call $again local.get 1 i32.add local.set 1
          local.get 0 i32.const 1 i32.sub local.tee 0 i32.const 0xff i32.and br_if 0 end
        local.get 1 i32.const 0x7fffffff i32.or i32.load))'''
    # Inside the module $again is both a function and the import: name the import apart.
    wat = wat.replace('(func $again (param i32) (result i32)))', '(func $hagain (param i32) (result i32)))') \
             .replace("local.get 0 call $again)\n      (func (export \"direct\")", "local.get 0 call $hagain)\n      (func (export \"direct\")") \
             .replace('"direct") (param i32) (result i32) local.get 0 call $again', '"direct") (param i32) (result i32) local.get 0 call $hagain') \
             .replace("loop local.get 0 call $again local.get 1", "loop local.get 0 call $hagain local.get 1")
    ns = (0, 1, 2, 5, 9, 0x100, 0x101, 0x103, 0x200, 0x202, 0x400, 0x401, 0x403)
    return wat, [(f, [n], None) for f in ("again", "direct", "outer", "leaf") for n in ns]


def constants():
    """Callees whose arguments are constant at some or all sites, with trapping specializations."""
    work = "local.get 1 i32.const 3 i32.mul i32.const 9 i32.rotl local.get 0 i32.xor local.set 1 " * 24
    wat = f'''(module (memory 1) (data (i32.const 0) "0123456789abcdef")
      (func $kind (param i32 i32 i64) (result i64)
        {work}
        block block block block local.get 0 br_table 0 1 2 3 end
          local.get 2 i64.const 5 i64.mul return end
          local.get 1 local.get 0 i32.const 1 i32.sub i32.div_s i64.extend_i32_s return end
          local.get 1 i32.const 0xffff i32.and i32.load i64.extend_i32_u return end
        loop local.get 2 i64.const 1 i64.add local.set 2 local.get 1 i32.const 1 i32.shr_u local.tee 1 br_if 0 end
        local.get 2)
      (func $addr (param i32 i32) (result i32)
        {work} local.get 1 local.get 0 i32.load i32.add local.get 0 i32.load8_u offset=12 i32.add)
      (func $zero (param i64 i32) (result i64) {"local.get 1 i32.const 5 i32.mul local.set 1 " * 40}
        local.get 0 i64.eqz if unreachable end local.get 1 i64.extend_i32_s local.get 0 i64.div_s)
      {" ".join(f'(func (export "kind{k}") (param i32 i64) (result i64) i32.const {k} local.get 0 local.get 1 call $kind)' for k in (0, 1, 2, 3, -1))}
      (func (export "kindall") (param i32 i64) (result i64)
        loop {" ".join(f"i32.const {k} local.get 0 local.get 1 call $kind local.set 1" for k in (0, 2, 3))}
          local.get 0 i32.const 1 i32.sub local.tee 0 br_if 0 end local.get 1)
      {" ".join(f'(func (export "addr{i}") (param i32) (result i32) i32.const {a} local.get 0 call $addr)' for i, a in enumerate((0, 65520, 65524, 65533, -4)))}
      {" ".join(f'(func (export "zero{i}") (param i32) (result i64) i64.const {a} local.get 0 call $zero)' for i, a in enumerate((0, 1, -1, -9223372036854775808)))})'''
    xs = (0, 1, 7, 0x80000000, M32)
    calls = [(f"kind{k}", [x, y], None) for k in (0, 1, 2, 3, -1) for x in xs for y in (0, M64)]
    calls += [("kindall", [n, 3], None) for n in (1, 5)]
    calls += [(f"addr{i}", [x], None) for i in range(5) for x in xs] + [(f"zero{i}", [x], None) for i in range(4) for x in xs]
    return wat, calls


def single_callers():
    """Functions with one call site and the exclusions: exported, in a table, referenced, recursive,
    in a cycle, or copied because their caller is itself inlined at several sites."""
    def work(n, l=0):
        return " ".join(f"local.get {l} i32.const {k * 37 + 5} i32.{('add', 'xor', 'mul', 'rotl')[k & 3]} local.set {l}" for k in range(n))
    sizes = (2, 30, 54, 55, 56, 90, 124, 125, 126, 160)  # four instructions each, around both length caps
    wat = f'''(module {imports()} (memory 1) (global $g (mut i32) (i32.const 2))
      (type $t (func (param i32) (result i32)))
      (table 4 funcref) (elem (i32.const 0) $intable $referred2) (elem declare func $referred)
      {" ".join(f'(func $s{n} (param i32) (result i32) {work(n)} local.get 0) (func (export "size{n}") (param i32) (result i32) local.get 0 call $s{n})' for n in sizes)}
      (func $exported (export "exported") (param i32) (result i32) {work(60)} local.get 0)
      (func (export "callexported") (param i32) (result i32) local.get 0 call $exported)
      (func $intable (param i32) (result i32) {work(60)} local.get 0)
      (func (export "calltable") (param i32) (result i32) local.get 0 call $intable local.get 0 i32.const 3 i32.and call_indirect (type $t))
      (func $referred2 (param i32) (result i32) local.get 0 i32.const 1 i32.add)
      (func $referred (param i32) (result i32) {work(60)} local.get 0)
      (func (export "callref") (param i32) (result i32)
        i32.const 2 ref.func $referred table.set 0 local.get 0 call $referred i32.const 2 call_indirect (type $t))
      (func $self (param i32) (result i32) {work(20)} local.get 0 i32.const 0xff00ff00 i32.and if (result i32)
          local.get 0 i32.const 9 i32.shr_u call $self else local.get 0 end)
      (func $even (param i32) (result i32) {work(30)} local.get 0 i32.const 255 i32.and i32.eqz if (result i32) i32.const 1 else local.get 0 i32.const 3 i32.shr_u call $odd end)
      (func $odd (param i32) (result i32) {work(30)} local.get 0 i32.const 255 i32.and i32.eqz if (result i32) i32.const 0 else local.get 0 i32.const 5 i32.shr_u call $even end)
      (func (export "cycle") (param i32) (result i32) local.get 0 call $even)
      (func $c4 (param i32) (result i32) {work(50)} local.get 0)
      (func $c3 (param i32) (result i32) {work(20)} local.get 0 call $c4)
      (func $c2 (param i32) (result i32) {work(50)} local.get 0 call $c3)
      (func $c1 (param i32) (result i32) {work(20)} local.get 0 call $c2)
      (func (export "chain") (param i32) (result i32) local.get 0 call $c1)
      (func $once (param i32) (result i32) {work(48)} local.get 0)
      (func $shared (param i32) (result i32) local.get 0 i32.const 1 i32.add call $once)
      {" ".join(f'(func (export "copy{k}") (param i32) (result i32) (local i32) loop local.get 0 call $shared local.get 1 i32.add local.set 1 local.get 0 i32.const 1 i32.shr_u local.tee 0 br_if 0 end local.get 1)' for k in range(3))}
      (func $trapper (param i32 i32) (result i32) {work(50)} local.get 0 i32.const 8 i32.shr_u i32.load local.get 1 i32.div_u local.set 0 i32.const 4 local.get 0 i32.store local.get 0)
      (func (export "trapcall") (param i32 i32) (result i32) i32.const 0 local.get 0 i32.store local.get 0 local.get 1 call $trapper)
      (func $cold (param i32) (result i32) (local i32)
        loop {work(40)} local.get 1 i32.const 1 i32.add local.tee 1 i32.const 9 i32.lt_u br_if 0 end
        block block block local.get 0 i32.const 3 i32.and br_table 0 1 2 end i32.const 77 return end local.get 0 return end local.get 0 i32.eqz)
      (func (export "coldcall") (param i32) (result i32) local.get 0 i32.const 1 i32.and if (result i32) local.get 0 call $cold else i32.const 5 end)
      (func $pair (param i64 f64) (result f64 i64) (local i64) {"local.get 0 i64.const 3 i64.mul local.get 2 i64.add local.tee 0 local.set 2 " * 40} local.get 1 f64.const 0.5 f64.mul local.get 0)
      (func (export "pair") (param i64 f64) (result i64) local.get 0 local.get 1 call $pair local.set 0 i64.trunc_sat_f64_s local.get 0 i64.add)
      (func $manylocals (param i32) (result i32) (local {"i32 " * 60}) {" ".join(f"local.get 0 i32.const {k} i32.mul local.set {k}" for k in range(1, 61))} {work(10)} {" ".join(f"local.get {k} local.get 0 i32.xor local.set 0" for k in range(1, 61))} local.get 0)
      (func (export "locals") (param i32) (result i32) local.get 0 call $manylocals)
      (func $hosty (param i32) (result i32) {work(30)} loop local.get 0 call $mix32 local.tee 0 i32.const 3 i32.and br_if 0 end local.get 0 i32.const 1 i32.and call $check {work(30)} local.get 0)
      (func (export "hosty") (param i32) (result i32) local.get 0 call $hosty global.get $g i32.add)
      (func (export "unreached") (param i32) (result i32) local.get 0 return local.get 0 call $never)
      (func $never (param i32) (result i32) {work(60)} local.get 0)
      (func $deep (param i32 i32) (result i32) local.get 0 i32.eqz if (result i32) local.get 1 else local.get 0 i32.const 1 i32.sub local.get 1 call $deeponce end)
      (func $deeponce (param i32 i32) (result i32) {work(60, 1)} local.get 0 local.get 1 call $deep)
      (func (export "deep") (param i32 i32) (result i32) local.get 0 local.get 1 call $deep)
      (func $starter {"global.get $g i32.const 3 i32.mul i32.const 1 i32.add global.set $g " * 40}) (start $starter)
      (func (export "started") (result i32) global.get $g))'''
    xs = (0, 1, 2, 3, 0x1234, 0x80000000, M32)
    one = [f"size{n}" for n in sizes] + ["exported", "callexported", "calltable", "callref", "cycle", "chain", "copy0", "copy1",
                                         "copy2", "coldcall", "locals", "hosty", "unreached"]
    calls = [(f, [x], None) for f in one for x in xs]
    calls += [("trapcall", [x, d], None) for x in (*xs, 5, 0x12345) for d in (0, 1, 3)]
    calls += [("pair", [x, y], "ok") for x in (0, 5, M64) for y in (0, 0x4059000000000000, 0xc059000000000000)]
    calls += [("deep", [n, 3], None) for n in (0, 1, 2, 100, *range(505, 516), *range(1015, 1028), 3000)] + [("started", [], "ok")]
    return wat, calls


def graph(gen, seed):
    """A random call graph. Most functions have one call site; some sites repeat, some callees are
    exported, and callers draw constants, loop indices or locals as arguments."""
    rnd = random.Random(seed)
    n = rnd.randint(3, 9)
    ty = [([rnd.choice(("i32", "i64")) for _ in range(rnd.randint(0, 3))], rnd.choice(("i32", "i64"))) for _ in range(n)]
    sites = {f: [] for f in range(n)}
    for f in range(1, n):  # callee f is called from functions before it
        for _ in range(1 if rnd.random() < 0.75 else rnd.randint(2, 3)):
            sites[rnd.randrange(f)].append(f)
    parts = []
    for f, (ps, rt) in enumerate(ty):
        g = gen(rnd, list(ps) + ["i32", "i64"] + [rnd.choice(("i32", "i64")) for _ in range(rnd.randint(0, 4))], True, [])
        body = " ".join(g.stmt() for _ in range(rnd.randint(1, 5)))
        for callee in sites[f]:
            cps, crt = ty[callee]
            args = " ".join(f"{t}.const {rnd.choice((0, 1, -1, 12, 65535))}" if rnd.random() < 0.4 else g.expr(t) for t in cps)
            # The two locals after the parameters collect call results.
            sink = len(ps) + (0 if crt == "i32" else 1)
            call = f"{args} call $f{callee} local.get {sink} {crt}.xor local.set {sink}"
            if rnd.random() < 0.3:
                call += " local.get {0} i64.extend_i32_u i32.wrap_i64 {1} call $check".format(
                    len(ps), "i32.const 0x3f i32.and i32.const 0x2a i32.eq")
            kind = rnd.random()
            if kind < 0.3:
                g.locals.append("i32")
                k = len(g.locals) - 1
                call = f"i32.const {rnd.randint(1, 5)} local.set {k} loop {call} local.get {k} i32.const 1 i32.sub local.tee {k} br_if 0 end"
            elif kind < 0.5:
                call = f"{g.expr('i32')} if {call} end"
            body += " " + call + " " + g.stmt()
        tail = f"local.get {len(ps)} i64.extend_i32_s local.get {len(ps) + 1} i64.add {g.expr('i64')} i64.xor" + (" i32.wrap_i64" if rt == "i32" else "")
        export = f'(export "f{f}")' if f == 0 or rnd.random() < 0.15 else ""
        parts.append(f"(func $f{f} {export} (param {' '.join(ps)}) (result {rt}) (local {' '.join(g.locals[len(ps):])}) {body} {tail})")
    wat = f"(module {imports()} (memory 1 2) (data (i32.const 0) \"\\01\\23\\45\\67\\89\\ab\\cd\\ef\")\n" + "\n".join(parts) + ")"
    calls = [(f"f{f}", [rnd.choice((0, 1, 9, M32, 0x80000000, rnd.getrandbits(32))) if t == "i32" else rnd.getrandbits(64) for t in ty[f][0]], None)
             for f in range(n) if f'(export "f{f}")' in parts[f] for _ in range(3)]
    return wat, calls


def modules(gen, graphs=120):
    yield "leaves", *leaves()
    for np in range(9):
        yield f"host{np}", *host_loops(np)
    yield "limits", *host_limits()
    yield "reentry", *reentry()
    yield "constants", *constants()
    yield "single", *single_callers()
    for seed in range(graphs):
        yield f"graph{seed}", *graph(gen, seed)
