#!/usr/bin/env python3
"""Writes the glue between wasm2c's kernel and the runner's one import handler.

    aot_imports.py unk.h aot_imports.inc
    aot_imports.py --virgl virgl.h virgl_imports.inc        (desktop/cleverbox_virgl_aot.c)

For each function that the ahead-of-time compiled kernel imports (declared in wasm2c's unk.h), one
C function that hands its arguments to aot_call() (desktop/cleverbox_aot.c), and the table of names
from which the module's import kinds are made.
"""
import re
import sys

DECL = re.compile(r"^(u32|u64|void) w2c_(unkernel|wasi__snapshot__preview1)_(\w+)\(struct \w+\s*\*((?:, u(?:32|64))*)\);$")

# The kernel's futex instructions as imports, with the opcodes that jit/unkernel_smp.c knows.
FUTEX = {"cbx_atomic_notify": 0, "cbx_atomic_wait32": 1, "cbx_atomic_wait64": 2}


VIRGL = re.compile(r"^(u32|u64|f32|f64|void) w2c_virgl_(env|wasi)_(\w+)\(struct \w+\s*\*((?:, [uf](?:32|64))*)\);$")


def virgl(header: str, to: str) -> int:
    """The same for the 3D renderer, whose imports also take and give floating-point numbers."""
    funcs = [m.groups() for m in map(VIRGL.match, open(header)) if m]
    if len(funcs) < 180:
        sys.exit(f"aot_imports: only {len(funcs)} imports in {header}; has wasm2c's output changed?")
    plain = lambda name: name.replace("0x5F", "_") if name.startswith("0x5F") else name
    out = ["/* Made by desktop/aot_imports.py. */", "static const char *const virgl_import_names[] = {"]
    out += [f'    "{plain(name)}",' for _, _, name, _ in funcs] + ["};"]
    for i, (ret, mod, name, params) in enumerate(funcs):
        types = re.findall(r"[uf]32|[uf]64", params)
        args = "".join(f", {t} a{k}" for k, t in enumerate(types))
        values = ", ".join(f"bits_{t}(a{k})" if t[0] == "f" else f"a{k}" for k, t in enumerate(types)) or "0"
        call = f"virgl_import(i->a, {i}, (const uint64_t[]){{{values}}}, {len(types)}, {int(ret != 'void')})"
        body = f"(void){call};" if ret == "void" else f"return {ret}_bits({call});" if ret[0] == "f" else f"return ({ret}){call};"
        out.append(f"{ret} w2c_virgl_{mod}_{name}(struct w2c_virgl_{mod} *i{args}) {{ {body} }}")
    with open(to, "w") as f:
        f.write("\n".join(out) + "\n")
    return 0


def main() -> int:
    if sys.argv[1] == "--virgl":
        return virgl(*sys.argv[2:4])
    funcs = [m.groups() for m in map(DECL.match, open(sys.argv[1])) if m]
    if len(funcs) < 80:
        sys.exit(f"aot_imports: only {len(funcs)} imports in {sys.argv[1]}; has wasm2c's output changed?")
    out = ["/* Made by desktop/aot_imports.py. */", "static const char *const aot_import_names[][2] = {"]
    for _, mod, name, _ in funcs:
        out.append(f'    {{"{mod.replace("__", "_")}", "{name}"}},')
    out.append("};")
    for i, (ret, mod, name, params) in enumerate(funcs):
        types = re.findall(r"u32|u64", params)
        args = "".join(f", {t} a{k}" for k, t in enumerate(types))
        values = ", ".join(f"a{k}" for k in range(len(types))) or "0"
        call = f"aot_call(i->v, {i}, (const uint64_t[]){{{values}}}, {len(types)}, {int(ret != 'void')})"
        body = f"(void){call};" if ret == "void" else f"return ({ret}){call};"
        if name in FUTEX:
            body = f"return aot_futex(i->v, {FUTEX[name]}, {values}{', 0' if len(types) == 2 else ''});"
        out.append(f"{ret} w2c_{mod}_{name}(struct w2c_{mod} *i{args}) {{ {body} }}")
    with open(sys.argv[2], "w") as f:
        f.write("\n".join(out) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
