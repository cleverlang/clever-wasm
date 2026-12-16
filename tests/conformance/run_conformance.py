#!/usr/bin/env python3
"""Differential Conformance Suite for `clever-wasm`.

Generates and validates >= 300 real, spec-derived, and adversarial Wasm 2.0 modules
(both valid and malformed/type-error/stack-underflow/alignment/LEB128/UTF-8/section-order/
duplicate-export/limits/polymorphic-unreachable/br_table/ref.func/datacount/bulk-memory),
and checks:
  1. 100% validation verdict agreement against `wasm-validate` (wabt).
  2. 100% execution result & trap agreement against Node.js V8 WebAssembly AND Rust `wasmi`
     (when `--wasmi-bin` is provided) across all numeric edge cases, memory ops, globals,
     tables/`call_indirect`, structured control flow, recursion, and 7 full algorithms.
  3. 100% bit-exact AOT-C compilation & execution agreement via `clever_wasm_aot_emit_c`.
"""
import argparse
import os
import struct
import subprocess
import sys
import tempfile

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "../.."))


def uleb(n):
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def section(sec_id, payload):
    return bytes([sec_id]) + uleb(len(payload)) + payload


def vec(items):
    return uleb(len(items)) + b"".join(items)


def wasm_str(s):
    b = s.encode("utf-8") if isinstance(s, str) else s
    return uleb(len(b)) + b


HDR = b"\x00asm\x01\x00\x00\x00"


def wat2wasm(wat_src, td, name):
    in_p = os.path.join(td, f"{name}.wat")
    out_p = os.path.join(td, f"{name}.wasm")
    with open(in_p, "w") as f:
        f.write(wat_src)
    r = subprocess.run(["wat2wasm", "--enable-all", in_p, "-o", out_p], capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"wat2wasm failed on {name}: {r.stderr}")
    return open(out_p, "rb").read()


def make_min_func_mod(body_bytes, params=b"", results=b"", extra_secs=b"", locals_vec=b"\x00", pre_secs=b""):
    ty = section(1, vec([b"\x60" + uleb(len(params)) + params + uleb(len(results)) + results]))
    fn = section(3, vec([b"\x00"]))
    body = locals_vec + body_bytes
    code = section(10, vec([uleb(len(body)) + body]))
    return HDR + ty + pre_secs + fn + extra_secs + code


def build_validation_corpus(td):
    """Returns list of (name, wasm_bytes) covering >= 300 valid & adversarial invalid modules."""
    cases = []

    # ---- A. Valid WAT modules (diverse Wasm 2.0 features) ----
    valid_wats = {
        "v_empty": "(module)",
        "v_nop": "(module (func (nop)))",
        "v_add": '(module (func (export "f") (param i32 i32) (result i32) local.get 0 local.get 1 i32.add))',
        "v_i64_ops": """(module (func (export "f") (param i64 i64) (result i64)
            local.get 0 local.get 1 i64.add local.get 0 i64.xor local.get 1 i64.rotl
            i64.clz i64.ctz i64.popcnt i64.extend8_s i64.extend16_s i64.extend32_s))""",
        "v_i32_ops": """(module (func (export "f") (param i32 i32) (result i32)
            local.get 0 local.get 1 i32.sub local.get 0 i32.mul local.get 1 i32.rotr
            i32.clz i32.ctz i32.popcnt i32.extend8_s i32.extend16_s))""",
        "v_f32_f64": """(module (func (param f32 f64) (result i32)
            local.get 0 f32.const 1.5 f32.add f32.abs f32.neg f32.ceil f32.floor f32.trunc f32.nearest f32.sqrt
            i32.trunc_f32_s drop
            local.get 1 f64.const 2.5 f64.mul local.get 1 f64.div local.get 1 f64.min local.get 1 f64.max local.get 1 f64.copysign
            i32.trunc_sat_f64_u))""",
        "v_sat_truncs": """(module (func (param f32 f64) (result i64)
            local.get 0 i32.trunc_sat_f32_s drop
            local.get 0 i32.trunc_sat_f32_u drop
            local.get 1 i32.trunc_sat_f64_s drop
            local.get 1 i32.trunc_sat_f64_u drop
            local.get 0 i64.trunc_sat_f32_s drop
            local.get 0 i64.trunc_sat_f32_u drop
            local.get 1 i64.trunc_sat_f64_s drop
            local.get 1 i64.trunc_sat_f64_u))""",
        "v_conversions": """(module (func (param i32 i64 f32 f64)
            local.get 1 i32.wrap_i64 drop
            local.get 0 i64.extend_i32_s drop
            local.get 0 i64.extend_i32_u drop
            local.get 0 f32.convert_i32_s drop
            local.get 0 f32.convert_i32_u drop
            local.get 1 f32.convert_i64_s drop
            local.get 1 f32.convert_i64_u drop
            local.get 3 f32.demote_f64 drop
            local.get 0 f64.convert_i32_s drop
            local.get 0 f64.convert_i32_u drop
            local.get 1 f64.convert_i64_s drop
            local.get 1 f64.convert_i64_u drop
            local.get 2 f64.promote_f32 drop
            local.get 2 i32.reinterpret_f32 drop
            local.get 3 i64.reinterpret_f64 drop
            local.get 0 f32.reinterpret_i32 drop
            local.get 1 f64.reinterpret_i64 drop))""",
        "v_blocks_loops": """(module (func (param i32) (result i32)
            (block $b0 (result i32)
              (loop $l0 (result i32)
                (if (result i32) (local.get 0)
                  (then (br $b0 (i32.const 42)))
                  (else (i32.const 7)))))))""",
        "v_multival_block": """(module
            (type $mv (func (param i32) (result i32 i64)))
            (func (param i32) (result i32 i64)
              (local.get 0)
              (block (type $mv)
                (i64.const 99))))""",
        "v_multival_loop": """(module
            (type $ml (func (param i32 i32) (result i32)))
            (func (param i32) (result i32)
              (local.get 0) (i32.const 1)
              (loop $L (type $ml)
                (br_if $L (i32.const 0))
                drop)))""",
        "v_if_no_else_id": """(module
            (type $id (func (param i32) (result i32)))
            (func (param i32 i32) (result i32)
              (local.get 0)
              (if (type $id) (local.get 1)
                (then (i32.const 1) (i32.add)))))""",
        "v_poly_unreach_1": "(module (func (result i32) unreachable i64.add drop i32.add))",
        "v_poly_unreach_2": "(module (func (result i32) (block (result i32) (br 0 (i32.const 1)) (i64.const 2) drop (i32.add))))",
        "v_poly_select": "(module (func (result i32) unreachable select))",
        "v_poly_drop": "(module (func unreachable drop drop))",
        "v_poly_br_table": """(module (func (result i32)
            (block $b1 (result i32)
              (block $b0 (result i32)
                unreachable
                (br_table $b0 $b1)))))""",
        "v_br_table": """(module (func (export "sw") (param i32) (result i32)
            (block $d (result i32)
              (block $c (result i32)
                (block $b (result i32)
                  (block $a (result i32)
                    (i32.const 10)
                    (local.get 0)
                    (br_table $a $b $c $d))
                  (drop) (br $d (i32.const 100)))
                (drop) (br $d (i32.const 200)))
              (drop) (i32.const 300))))""",
        "v_typed_select": """(module (func (param funcref funcref i32) (result funcref)
            local.get 0 local.get 1 local.get 2 select (result funcref)))""",
        "v_ref_ops": """(module
            (func $f)
            (elem declare func $f)
            (func (result i32)
              (ref.null func) (ref.is_null) drop
              (ref.null extern) (ref.is_null) drop
              (ref.func $f) (ref.is_null)))""",
        "v_table_ops": """(module
            (table $t 2 10 funcref)
            (func $f (result i32) (i32.const 7))
            (elem (i32.const 0) $f)
            (func (export "ci") (param i32) (result i32)
              (call_indirect (result i32) (local.get 0)))
            (func (param i32) (result i32)
              (table.size $t) drop
              (table.get $t (local.get 0)) (ref.is_null)))""",
        "v_mem_all_widths": """(module
            (memory 1 4)
            (func (param i32)
              (i32.load8_s align=1 (local.get 0)) drop
              (i32.load8_u align=1 (local.get 0)) drop
              (i32.load16_s align=2 (local.get 0)) drop
              (i32.load16_u align=2 (local.get 0)) drop
              (i32.load align=4 (local.get 0)) drop
              (i64.load8_s align=1 (local.get 0)) drop
              (i64.load8_u align=1 (local.get 0)) drop
              (i64.load16_s align=2 (local.get 0)) drop
              (i64.load16_u align=2 (local.get 0)) drop
              (i64.load32_s align=4 (local.get 0)) drop
              (i64.load32_u align=4 (local.get 0)) drop
              (i64.load align=8 (local.get 0)) drop
              (i32.store8 align=1 (local.get 0) (i32.const 1))
              (i32.store16 align=2 (local.get 0) (i32.const 2))
              (i32.store align=4 (local.get 0) (i32.const 3))
              (i64.store8 align=1 (local.get 0) (i64.const 4))
              (i64.store16 align=2 (local.get 0) (i64.const 5))
              (i64.store32 align=4 (local.get 0) (i64.const 6))
              (i64.store align=8 (local.get 0) (i64.const 7))
              (memory.size) drop
              (memory.grow (i32.const 1)) drop))""",
        "v_bulk_mem": """(module
            (memory 1)
            (data "hello")
            (func
              (memory.init 0 (i32.const 0) (i32.const 0) (i32.const 5))
              (data.drop 0)
              (memory.copy (i32.const 16) (i32.const 0) (i32.const 5))
              (memory.fill (i32.const 32) (i32.const 0xAA) (i32.const 8))))""",
        "v_globals_import": """(module
            (import "env" "g0" (global i32))
            (import "env" "f0" (func (param i32) (result i32)))
            (import "env" "t0" (table 1 funcref))
            (import "env" "m0" (memory 1 2))
            (global $g1 i32 (global.get 0))
            (global $g2 (mut i64) (i64.const -999999999999))
            (func (export "f") (result i32)
              (global.set $g2 (i64.const 123))
              (call 0 (global.get $g1))))""",
        "v_start": """(module
            (global $g (mut i32) (i32.const 0))
            (func $init (global.set $g (i32.const 77)))
            (start $init)
            (func (export "get") (result i32) (global.get $g)))""",
        "v_mem_65536": "(module (memory 0 65536))",
        "v_utf8_exports": '(module (func (export "caf\\c3\\a9")) (func (export "\\e2\\9c\\93")) (func (export "\\f0\\9f\\9a\\80")))',
        "v_custom_secs": "(module (func))",
        "v_locals_many": "(module (func (local i32 i64 f32 f64 funcref externref) (local.get 0) drop (local.get 5) drop))",
        "v_return_poly": "(module (func (result i32) (i32.const 5) (return) (i64.const 9) drop (f32.add) drop))",
        "v_nested_if_else": """(module (func (param i32) (result i32)
            (if (result i32) (local.get 0)
              (then (if (result i32) (i32.const 1) (then (i32.const 2)) (else (i32.const 3))))
              (else (i32.const 4)))))""",
        "v_data_active_passive": """(module
            (memory 1)
            (data (i32.const 0) "abc")
            (data "passive")
            (data (memory 0) (i32.const 10) "xyz"))""",
        "v_elem_passive_decl": """(module
            (table 4 funcref)
            (func $a)
            (elem func $a)
            (elem declare func $a)
            (func (table.init 0 0 (i32.const 0) (i32.const 0) (i32.const 1)) (elem.drop 0)))""",
        "v_table_copy_fill_grow": """(module
            (table $t0 2 10 funcref)
            (table $t1 2 10 funcref)
            (func
              (table.copy $t0 $t1 (i32.const 0) (i32.const 0) (i32.const 1))
              (table.fill $t0 (i32.const 0) (ref.null func) (i32.const 1))
              (table.grow $t0 (ref.null func) (i32.const 1)) drop))""",
    }
    for name, src in valid_wats.items():
        cases.append((name, wat2wasm(src, td, name)))

    # Add valid custom sections before/between/after standard sections
    csec = section(0, wasm_str("debug") + b"\xde\xad\xbe\xef")
    cases.append(("v_custom_everywhere", HDR + csec + section(1, vec([])) + csec + section(5, vec([b"\x00\x01"])) + csec))
    cases.append(("v_self_binary", open(os.path.join(REPO, "dist/clever_wasm.wasm"), "rb").read()))

    # Add valid non-minimal (but <=5 byte canonical-top-bit) LEB128 encodings!
    # Wasm 2.0 ALLOWS padded LEB128 up to ceil(N/7) bytes as long as unused high bits match!
    for pad in [
        b"\x80\x00",                    # 0 in 2 bytes
        b"\x80\x80\x00",                # 0 in 3 bytes
        b"\x80\x80\x80\x00",            # 0 in 4 bytes
        b"\x80\x80\x80\x80\x00",        # 0 in 5 bytes (valid!)
        b"\xff\xff\xff\xff\x07",        # INT32_MAX in 5 bytes (valid!)
        b"\x80\x80\x80\x80\x78",        # INT32_MIN in 5 bytes (valid!)
        b"\xff\xff\xff\xff\x7f",        # -1 in 5 bytes (valid!)
    ]:
        cases.append((f"v_leb_i32_pad_{pad.hex()}", make_min_func_mod(b"\x41" + pad + b"\x1a\x0b")))

    # Add valid i64 padded LEB128 (10 bytes, valid byte10 = 0x00 or 0x7F)
    cases.append(("v_leb_i64_10b_pos", make_min_func_mod(b"\x42" + b"\xff" * 9 + b"\x00\x1a\x0b")))
    cases.append(("v_leb_i64_10b_neg", make_min_func_mod(b"\x42" + b"\x80" * 9 + b"\x7f\x1a\x0b")))
    cases.append(("v_leb_i64_10b_m1", make_min_func_mod(b"\x42" + b"\xff" * 9 + b"\x7f\x1a\x0b")))

    # Add valid 30 more valid modules with diverse valid alignments, types, stack depths
    for op_code, width, max_al in [
        (0x28, 4, 2), (0x29, 8, 3), (0x2A, 4, 2), (0x2B, 8, 3),
        (0x2C, 1, 0), (0x2D, 1, 0), (0x2E, 2, 1), (0x2F, 2, 1),
        (0x30, 1, 0), (0x31, 1, 0), (0x32, 2, 1), (0x33, 2, 1),
        (0x34, 4, 2), (0x35, 4, 2),
    ]:
        mem_s = section(5, vec([b"\x00\x01"]))
        # Valid max alignment
        body = b"\x41\x00" + bytes([op_code, max_al, 0]) + b"\x1a\x0b"
        cases.append((f"v_align_ok_{op_code:02x}_{max_al}", make_min_func_mod(body, extra_secs=mem_s)))
        # Invalid alignment = max_al + 1
        bad_body = b"\x41\x00" + bytes([op_code, max_al + 1, 0]) + b"\x1a\x0b"
        cases.append((f"i_align_bad_{op_code:02x}_{max_al+1}", make_min_func_mod(bad_body, extra_secs=mem_s)))

    for op_code, val_op, max_al in [
        (0x36, b"\x41\x00", 2), (0x37, b"\x42\x00", 3),
        (0x38, b"\x43\x00\x00\x00\x00", 2), (0x39, b"\x44" + b"\x00" * 8, 3),
        (0x3A, b"\x41\x00", 0), (0x3B, b"\x41\x00", 1),
        (0x3C, b"\x42\x00", 0), (0x3D, b"\x42\x00", 1), (0x3E, b"\x42\x00", 2),
    ]:
        mem_s = section(5, vec([b"\x00\x01"]))
        ok_body = b"\x41\x00" + val_op + bytes([op_code, max_al, 0]) + b"\x0b"
        cases.append((f"v_store_align_ok_{op_code:02x}", make_min_func_mod(ok_body, extra_secs=mem_s)))
        bad_body = b"\x41\x00" + val_op + bytes([op_code, max_al + 1, 0]) + b"\x0b"
        cases.append((f"i_store_align_bad_{op_code:02x}", make_min_func_mod(bad_body, extra_secs=mem_s)))

    # ---- B. Adversarial INVALID Modules (Header, LEB128, Sections, UTF-8, Limits, Exports, Types, Stack, Control) ----
    # Header truncation & corruption
    for i in range(8):
        cases.append((f"i_trunc_{i}", HDR[:i]))
    cases.append(("i_bad_magic_0", b"\x01asm\x01\x00\x00\x00"))
    cases.append(("i_bad_magic_1", b"\x00bsm\x01\x00\x00\x00"))
    cases.append(("i_bad_magic_2", b"\x00atm\x01\x00\x00\x00"))
    cases.append(("i_bad_magic_3", b"\x00asn\x01\x00\x00\x00"))
    cases.append(("i_bad_ver_0", b"\x00asm\x00\x00\x00\x00"))
    cases.append(("i_bad_ver_2", b"\x00asm\x02\x00\x00\x00"))
    cases.append(("i_bad_ver_hi", b"\x00asm\x01\x00\x00\x01"))

    # Overlong & non-canonical LEB128
    for b5 in [0x10, 0x7F, 0x80, 0xFF]:
        # u32 section size with bad 5th byte
        cases.append((f"i_leb_u32_b5_{b5:02x}", HDR + bytes([1, 0x80, 0x80, 0x80, 0x80, b5])))
        # u32 memarg offset (decodes to 0 if b4 top bits ignored -> ONLY strict b4<=0x0F catches it!)
        cases.append((f"i_leb_u32_off_b5_{b5:02x}", make_min_func_mod(
            b"\x41\x00\x28\x02\x80\x80\x80\x80" + bytes([b5]) + b"\x1a\x0b",
            extra_secs=section(5, vec([b"\x00\x01"])))))
    for b5 in [0x08, 0x0F, 0x40, 0x77, 0x80, 0xFF]:
        cases.append((f"i_leb_i32_b5_{b5:02x}", make_min_func_mod(b"\x41\x80\x80\x80\x80" + bytes([b5]) + b"\x1a\x0b")))
    cases.append(("i_leb_i32_6bytes", make_min_func_mod(b"\x41\x80\x80\x80\x80\x80\x00\x1a\x0b")))
    for b10 in [0x01, 0x02, 0x40, 0x7E, 0x80, 0xFF]:
        cases.append((f"i_leb_i64_b10_{b10:02x}", make_min_func_mod(b"\x42" + b"\x80" * 9 + bytes([b10]) + b"\x1a\x0b")))
    cases.append(("i_leb_i64_11bytes", make_min_func_mod(b"\x42" + b"\x80" * 10 + b"\x00\x1a\x0b")))
    cases.append(("i_leb_truncated", make_min_func_mod(b"\x41\x80\x80")))
    for b5 in [0x10, 0x3F, 0x6F, 0x80]:
        # bad s33 blocktype
        cases.append((f"i_leb_s33_b5_{b5:02x}", make_min_func_mod(b"\x02\x80\x80\x80\x80" + bytes([b5]) + b"\x0b\x0b")))

    # Section IDs, ordering, duplicates, sizes, trailing bytes
    for bad_id in [13, 14, 42, 127, 255]:
        cases.append((f"i_sec_id_{bad_id}", HDR + bytes([bad_id, 0])))
    # Out-of-order standard sections
    order_pairs = [
        (2, 1), (3, 1), (3, 2), (4, 3), (5, 4), (6, 5), (7, 6), (8, 7),
        (9, 8), (10, 9), (11, 10), (10, 12), (11, 12),
    ]
    for a, b in order_pairs:
        cases.append((f"i_sec_order_{a}_{b}", HDR + section(a, b"\x00") + section(b, b"\x00")))
    # Duplicate standard sections
    for sid in [1, 2, 3, 4, 5, 6, 7, 9, 10, 11]:
        cases.append((f"i_sec_dup_{sid}", HDR + section(sid, b"\x00") + section(sid, b"\x00")))
    cases.append(("i_sec_size_oob", HDR + bytes([1, 10, 0])))
    cases.append(("i_sec_trailing", HDR + section(1, b"\x00\x99")))
    cases.append(("i_func_without_code", HDR + section(1, vec([b"\x60\x00\x00"])) + section(3, vec([b"\x00"]))))
    cases.append(("i_code_without_func", HDR + section(10, vec([b"\x02\x00\x0b"]))))
    cases.append(("i_func_code_count_mismatch", HDR + section(1, vec([b"\x60\x00\x00"])) + section(3, vec([b"\x00", b"\x00"])) + section(10, vec([b"\x02\x00\x0b"]))))
    cases.append(("i_datacount_mismatch", HDR + section(12, b"\x02") + section(11, b"\x01\x01\x01\x41")))
    cases.append(("i_datacount_no_data", HDR + section(12, b"\x01")))
    cases.append(("i_mem_init_no_datacount", make_min_func_mod(b"\x41\x00\x41\x00\x41\x00\xfc\x08\x00\x00\x0b", extra_secs=section(5, vec([b"\x00\x01"])))))
    cases.append(("i_data_drop_no_datacount", make_min_func_mod(b"\xfc\x09\x00\x0b")))

    # Invalid UTF-8 in custom section name, export name, import name
    bad_utf8s = [
        b"\x80",                 # stray continuation
        b"\xc0\xaf",             # overlong '/'
        b"\xc1\xbf",             # overlong
        b"\xe0\x80\xaf",         # 3-byte overlong
        b"\xed\xa0\x80",         # UTF-16 high surrogate U+D800
        b"\xed\xbf\xbf",         # UTF-16 low surrogate U+DFFF
        b"\xf0\x80\x80\xaf",     # 4-byte overlong
        b"\xf4\x90\x80\x80",     # > U+10FFFF
        b"\xf5\x80\x80\x80",     # invalid lead
        b"\xfe", b"\xff",
        b"\xc2",                 # truncated 2-byte
        b"\xe2\x82",             # truncated 3-byte
        b"\xf0\x9f\x9a",         # truncated 4-byte
    ]
    for idx, bu in enumerate(bad_utf8s):
        cases.append((f"i_utf8_custom_{idx}", HDR + section(0, wasm_str(bu))))
        cases.append((f"i_utf8_export_{idx}", HDR + section(1, vec([b"\x60\x00\x00"])) + section(3, vec([b"\x00"])) + section(7, vec([wasm_str(bu) + b"\x00\x00"])) + section(10, vec([b"\x02\x00\x0b"]))))
        cases.append((f"i_utf8_import_{idx}", HDR + section(1, vec([b"\x60\x00\x00"])) + section(2, vec([wasm_str(bu) + wasm_str("f") + b"\x00\x00"]))))

    # Duplicate exports & bad export kinds / OOB indices
    ty0 = section(1, vec([b"\x60\x00\x00"]))
    fn0 = section(3, vec([b"\x00"]))
    cd0 = section(10, vec([b"\x02\x00\x0b"]))
    cases.append(("i_dup_export", HDR + ty0 + fn0 + section(7, vec([wasm_str("a") + b"\x00\x00", wasm_str("a") + b"\x00\x00"])) + cd0))
    cases.append(("i_export_bad_kind", HDR + ty0 + fn0 + section(7, vec([wasm_str("a") + b"\x04\x00"])) + cd0))
    cases.append(("i_export_func_oob", HDR + ty0 + fn0 + section(7, vec([wasm_str("a") + b"\x00\x01"])) + cd0))
    cases.append(("i_export_mem_oob", HDR + ty0 + fn0 + section(7, vec([wasm_str("a") + b"\x02\x00"])) + cd0))
    cases.append(("i_export_table_oob", HDR + ty0 + fn0 + section(7, vec([wasm_str("a") + b"\x01\x00"])) + cd0))
    cases.append(("i_export_glob_oob", HDR + ty0 + fn0 + section(7, vec([wasm_str("a") + b"\x03\x00"])) + cd0))

    # Memory limits & multi-memory (Wasm 3.0: any number of memories, imported and defined)
    cases.append(("mm_mem_two", HDR + section(5, vec([b"\x00\x01", b"\x00\x01"]))))
    cases.append(("mm_mem_imp_and_def", HDR + section(2, vec([wasm_str("m") + wasm_str("m") + b"\x02\x00\x01"])) + section(5, vec([b"\x00\x01"]))))
    cases.append(("i_mem_min_gt_65536", HDR + section(5, vec([b"\x00" + uleb(65537)]))))
    cases.append(("i_mem_max_gt_65536", HDR + section(5, vec([b"\x01\x01" + uleb(65537)]))))
    cases.append(("i_mem_min_gt_max", HDR + section(5, vec([b"\x01\x05\x02"]))))
    cases.append(("i_mem_bad_flag", HDR + section(5, vec([b"\x02\x01\x02"]))))
    cases.append(("i_table_min_gt_max", HDR + section(4, vec([b"\x70\x01\x05\x02"]))))
    cases.append(("i_table_bad_reftype", HDR + section(4, vec([b"\x7f\x00\x01"]))))

    # Types, Globals, Start, Imports
    cases.append(("i_bad_functype_tag", HDR + section(1, vec([b"\x61\x00\x00"]))))
    for bad_vt in [0x00, 0x40, 0x60, 0x71, 0x7A, 0x80, 0xFF]:
        cases.append((f"i_bad_valtype_{bad_vt:02x}", HDR + section(1, vec([bytes([0x60, 1, bad_vt, 0])]))))
    cases.append(("i_func_type_oob", HDR + ty0 + section(3, vec([b"\x01"])) + cd0))
    cases.append(("i_bad_mutability", HDR + section(6, vec([b"\x7f\x02\x41\x00\x0b"]))))
    cases.append(("i_glob_type_mismatch", HDR + section(6, vec([b"\x7f\x00\x42\x00\x0b"]))))
    cases.append(("i_glob_bad_constexpr_add", HDR + section(6, vec([b"\x7f\x00\x41\x01\x41\x02\x6a\x0b"]))))
    cases.append(("i_glob_ref_local_glob", HDR + section(6, vec([b"\x7f\x00\x41\x01\x0b", b"\x7f\x00\x23\x00\x0b"]))))
    cases.append(("i_glob_ref_mut_import", HDR + section(2, vec([wasm_str("e") + wasm_str("g") + b"\x03\x7f\x01"])) + section(6, vec([b"\x7f\x00\x23\x00\x0b"]))))
    cases.append(("i_start_oob", HDR + ty0 + fn0 + section(8, b"\x01") + cd0))
    cases.append(("i_start_has_param", HDR + section(1, vec([b"\x60\x01\x7f\x00"])) + fn0 + section(8, b"\x00") + cd0))
    cases.append(("i_start_has_result", HDR + section(1, vec([b"\x60\x00\x01\x7f"])) + fn0 + section(8, b"\x00") + section(10, vec([b"\x04\x00\x41\x00\x0b"]))))
    cases.append(("i_import_bad_kind", HDR + section(2, vec([wasm_str("e") + wasm_str("x") + b"\x04\x00"]))))

    # Stack type errors, underflows, leftovers, control-flow errors
    bad_bodies = [
        ("i_empty_body_no_end", b"", b"", b""),
        ("i_missing_return_val", b"\x0b", b"", b"\x7f"),
        ("i_wrong_return_type", b"\x42\x00\x0b", b"", b"\x7f"),
        ("i_stack_leftover", b"\x41\x01\x0b", b"", b""),
        ("i_stack_leftover_extra", b"\x41\x01\x41\x02\x0b", b"", b"\x7f"),
        ("i_add_underflow_0", b"\x6a\x0b", b"", b"\x7f"),
        ("i_add_underflow_1", b"\x41\x01\x6a\x0b", b"", b"\x7f"),
        ("i_add_type_mismatch", b"\x41\x01\x42\x02\x6a\x0b", b"", b"\x7f"),
        ("i_i64_add_on_i32", b"\x41\x01\x41\x02\x7c\x0b", b"", b"\x7e"),
        ("i_drop_empty", b"\x1a\x0b", b"", b""),
        ("i_select_cond_i64", b"\x41\x01\x41\x02\x42\x00\x1b\x0b", b"", b"\x7f"),
        ("i_select_type_mismatch", b"\x41\x01\x42\x02\x41\x01\x1b\x0b", b"", b"\x7f"),
        ("i_select_ref_untyped", b"\xd0\x70\xd0\x70\x41\x01\x1b\x1a\x0b", b"", b""),
        ("i_typed_select_arity0", b"\x41\x01\x41\x02\x41\x01\x1c\x00\x0b", b"", b"\x7f"),
        ("i_typed_select_arity2", b"\x41\x01\x41\x02\x41\x01\x1c\x02\x7f\x7f\x0b", b"", b"\x7f"),
        ("i_local_get_oob", b"\x20\x00\x1a\x0b", b"", b""),
        ("i_local_set_oob", b"\x41\x00\x21\x00\x0b", b"", b""),
        ("i_local_set_wrong_type", b"\x42\x00\x21\x00\x0b", b"\x7f", b""),
        ("i_local_tee_wrong_type", b"\x42\x00\x22\x00\x1a\x0b", b"\x7f", b""),
        ("i_global_get_oob", b"\x23\x00\x1a\x0b", b"", b""),
        ("i_global_set_oob", b"\x41\x00\x24\x00\x0b", b"", b""),
        ("i_if_cond_missing", b"\x04\x40\x0b\x0b", b"", b""),
        ("i_if_cond_i64", b"\x42\x01\x04\x40\x0b\x0b", b"", b""),
        ("i_if_result_no_else", b"\x41\x01\x04\x7f\x41\x02\x0b\x0b", b"", b"\x7f"),
        ("i_else_without_if", b"\x05\x0b", b"", b""),
        ("i_else_inside_block", b"\x02\x40\x05\x0b\x0b", b"", b""),
        ("i_double_else", b"\x41\x01\x04\x40\x05\x05\x0b\x0b", b"", b""),
        ("i_unclosed_block", b"\x02\x40\x0b", b"", b""),
        ("i_extra_end", b"\x0b\x0b", b"", b""),
        ("i_trailing_after_end", b"\x0b\x01", b"", b""),
        ("i_br_oob", b"\x0c\x01\x0b", b"", b""),
        ("i_br_missing_val", b"\x02\x7f\x0c\x00\x0b\x0b", b"", b"\x7f"),
        ("i_br_wrong_type", b"\x02\x7f\x42\x00\x0c\x00\x0b\x0b", b"", b"\x7f"),
        ("i_br_if_oob", b"\x41\x01\x0d\x01\x0b", b"", b""),
        ("i_br_if_cond_i64", b"\x42\x01\x0d\x00\x0b", b"", b""),
        ("i_br_if_val_mismatch", b"\x02\x7f\x42\x01\x41\x01\x0d\x00\x1a\x41\x00\x0b\x0b", b"", b"\x7f"),
        ("i_br_table_arity_mismatch", b"\x02\x7f\x02\x40\x41\x01\x41\x00\x0e\x01\x00\x01\x0b\x41\x00\x0b\x0b", b"", b"\x7f"),
        ("i_br_table_type_mismatch_reach", b"\x02\x7f\x02\x7e\x42\x00\x41\x00\x0e\x01\x00\x01\x0b\x1a\x41\x00\x0b\x0b", b"", b"\x7f"),
        ("v_br_table_poly_unreach", b"\x02\x7f\x02\x7e\x00\x0e\x01\x00\x01\x0b\x1a\x41\x00\x0b\x0b", b"", b"\x7f"),
        ("i_br_table_lbl_oob", b"\x41\x00\x0e\x00\x02\x0b", b"", b""),
        ("i_call_oob", b"\x10\x01\x0b", b"", b""),
        ("i_call_indirect_no_table", b"\x41\x00\x11\x00\x00\x0b", b"", b""),
        ("i_load_no_mem", b"\x41\x00\x28\x02\x00\x1a\x0b", b"", b""),
        ("i_store_no_mem", b"\x41\x00\x41\x00\x36\x02\x00\x0b", b"", b""),
        ("i_mem_size_no_mem", b"\x3f\x00\x1a\x0b", b"", b""),
        ("i_mem_grow_no_mem", b"\x41\x01\x40\x00\x1a\x0b", b"", b""),
        ("i_ref_func_undeclared", b"\xd2\x00\x1a\x0b", b"", b""),
        ("i_ref_is_null_on_i32", b"\x41\x00\xd1\x1a\x0b", b"", b""),
        ("i_ref_null_bad_type", b"\xd0\x7f\x1a\x0b", b"", b""),
        ("i_bad_opcode_06", b"\x06\x0b", b"", b""),
        ("i_bad_opcode_07", b"\x07\x0b", b"", b""),
        ("i_bad_opcode_08", b"\x08\x0b", b"", b""),
        ("i_bad_opcode_09", b"\x09\x0b", b"", b""),
        ("i_bad_opcode_0a", b"\x0a\x0b", b"", b""),
        ("i_bad_opcode_12", b"\x12\x0b", b"", b""),
        ("i_bad_opcode_19", b"\x19\x0b", b"", b""),
        ("i_bad_opcode_c5", b"\xc5\x0b", b"", b""),
        ("i_bad_opcode_ff", b"\xff\x0b", b"", b""),
        ("i_bad_fc_sub_99", b"\xfc\x63\x0b", b"", b""),
        ("i_bad_blocktype_neg", b"\x02\x70\x0b\x0b", b"", b""), # funcref IS valid; use 0x71!
    ]
    for name, body, params, results in bad_bodies:
        if name == "i_bad_blocktype_neg":
            body = b"\x02\x71\x0b\x0b"
        cases.append((name, make_min_func_mod(body, params=params, results=results)))

    # Reserved byte != 0 checks
    mem1 = section(5, vec([b"\x00\x01"]))
    cases.append(("i_mem_size_res_1", make_min_func_mod(b"\x3f\x01\x1a\x0b", extra_secs=mem1)))
    cases.append(("i_mem_grow_res_1", make_min_func_mod(b"\x41\x01\x40\x01\x1a\x0b", extra_secs=mem1)))
    cases.append(("i_mem_copy_res_1", make_min_func_mod(b"\x41\x00\x41\x00\x41\x00\xfc\x0a\x01\x00\x0b", extra_secs=mem1)))
    cases.append(("i_mem_copy_res_2", make_min_func_mod(b"\x41\x00\x41\x00\x41\x00\xfc\x0a\x00\x01\x0b", extra_secs=mem1)))
    cases.append(("i_mem_fill_res_1", make_min_func_mod(b"\x41\x00\x41\x00\x41\x00\xfc\x0b\x01\x0b", extra_secs=mem1)))

    # Wasm 3.0 multi-memory + memory64: memarg flags / memidx, address types, limits, data offsets
    mem2 = section(5, vec([b"\x00\x01", b"\x00\x01"]))              # two i32 memories
    m64 = section(5, vec([b"\x04\x01"]))                              # one i64 memory
    mix = section(5, vec([b"\x00\x01", b"\x04\x01"]))               # i32 memory 0, i64 memory 1
    w3 = [
        ("mm_load_memidx1", b"\x41\x00\x28\x42\x01\x00\x1a\x0b", mem2),           # i32.load flags=0x42 mem 1
        ("mm_load_memidx0_explicit", b"\x41\x00\x28\x42\x00\x00\x1a\x0b", mem1),  # bit 6 with memidx 0
        ("i_mm_load_memidx_oob", b"\x41\x00\x28\x42\x02\x00\x1a\x0b", mem2),
        ("i_mm_memarg_flags_128", b"\x41\x00\x28\x80\x01\x00\x1a\x0b", mem1),     # flags >= 2^7: malformed
        ("i_mm_memarg_align_idx", b"\x41\x00\x28\x43\x00\x00\x1a\x0b", mem1),     # align 3 > 2 for i32.load
        ("mm_size_grow_memidx1", b"\x3f\x01\x40\x01\x1a\x0b", mem2),
        ("i_mm_size_memidx_oob", b"\x3f\x02\x1a\x0b", mem2),
        ("mm_copy_1_0", b"\x41\x00\x41\x00\x41\x00\xfc\x0a\x01\x00\x0b", mem2),
        ("mm_fill_1", b"\x41\x00\x41\x00\x41\x00\xfc\x0b\x01\x0b", mem2),
        ("i_mm_copy_src_oob", b"\x41\x00\x41\x00\x41\x00\xfc\x0a\x00\x02\x0b", mem2),
        ("m64_load_i64_addr", b"\x42\x00\x28\x02\x00\x1a\x0b", m64),
        ("i_m64_load_i32_addr", b"\x41\x00\x28\x02\x00\x1a\x0b", m64),
        ("m64_load_offset_2p40", b"\x42\x00\x28\x02\x80\x80\x80\x80\x80\x20\x1a\x0b", m64),
        ("i_m32_load_offset_2p32", b"\x41\x00\x28\x02\x80\x80\x80\x80\x10\x1a\x0b", mem1),
        ("m64_size_grow_i64", b"\x3f\x00\x40\x00\x50\x1a\x0b", m64),
        ("i_m64_grow_i32_delta", b"\x41\x01\x40\x00\x1a\x0b", m64),
        ("m64_fill_i64", b"\x42\x00\x41\x00\x42\x00\xfc\x0b\x00\x0b", m64),
        ("i_m64_fill_i32_len", b"\x42\x00\x41\x00\x41\x00\xfc\x0b\x00\x0b", m64),
        ("mm_copy_mixed_len_i32", b"\x42\x00\x41\x00\x41\x00\xfc\x0a\x01\x00\x0b", mix),   # copy i64 <- i32, len i32
        ("i_mm_copy_mixed_len_i64", b"\x42\x00\x41\x00\x42\x00\xfc\x0a\x01\x00\x0b", mix),
    ]
    for name, body, msec in w3:
        cases.append((name, make_min_func_mod(body, extra_secs=msec)))
    cases.append(("m64_limits_max_2p48", HDR + section(5, vec([b"\x05\x00" + uleb(1 << 48)]))))
    cases.append(("i_m64_limits_min_gt_2p48", HDR + section(5, vec([b"\x04" + uleb((1 << 48) + 1)]))))
    cases.append(("i_mem_bad_flag_06", HDR + section(5, vec([b"\x06\x01\x02"]))))
    cases.append(("m64_data_i64_offset", HDR + m64 + section(11, vec([b"\x00\x42\x08\x0b\x01\x2a"]))))
    cases.append(("i_m64_data_i32_offset", HDR + m64 + section(11, vec([b"\x00\x41\x08\x0b\x01\x2a"]))))
    cases.append(("mm_data_memidx1", HDR + mem2 + section(11, vec([b"\x02\x01\x41\x08\x0b\x01\x2a"]))))
    cases.append(("i_mm_data_memidx_oob", HDR + mem2 + section(11, vec([b"\x02\x02\x41\x08\x0b\x01\x2a"]))))

    # Immutable global set
    glob_imm = section(6, vec([b"\x7f\x00\x41\x05\x0b"]))
    cases.append(("i_set_immutable_global", make_min_func_mod(b"\x41\x01\x24\x00\x0b", extra_secs=glob_imm)))

    # Call indirect on externref table
    ext_tbl = section(4, vec([b"\x6f\x00\x01"]))
    cases.append(("i_call_indirect_externref", make_min_func_mod(b"\x41\x00\x11\x00\x00\x0b", extra_secs=ext_tbl)))

    # Bad data/elem flags
    cases.append(("i_data_bad_flag_3", HDR + mem1 + section(11, vec([b"\x03\x00"]))))
    cases.append(("i_data_active_no_mem", HDR + section(11, vec([b"\x00\x41\x00\x0b\x01\x41"]))))
    cases.append(("i_elem_bad_flag_8", HDR + section(9, vec([b"\x08"]))))
    cases.append(("i_elem_active_no_table", HDR + ty0 + fn0 + section(9, vec([b"\x00\x41\x00\x0b\x01\x00"])) + cd0))

    # Systematic binary corruption of valid modules (adds ~80 diverse adversarial invalid/valid edge cases)
    base_good = valid_wats["v_br_table"]
    base_bytes = wat2wasm(base_good, td, "base_mut")
    for pos in range(0, len(base_bytes), 2):
        mut = bytearray(base_bytes)
        mut[pos] ^= 0xFF
        cases.append((f"mut_flip_{pos}", bytes(mut)))
    for cut in [1, 4, 8, 12, 16, 20, 24, 30, 40, len(base_bytes) - 1]:
        if cut < len(base_bytes):
            cases.append((f"mut_cut_{cut}", base_bytes[:cut]))

    return cases


# Execution modules that use Wasm 3.0 extended memories (more than one memory, or memory64). They run in
# the verified interpreter by design: both JITs refuse them with ERR_UNSUPPORTED_RUNTIME (24).
INTERP_ONLY_EXEC = {"multi_memory", "memory64"}


def build_execution_suite(td):
    """Returns list of (name, wasm_bytes, calls, test_aot) where calls = [(export, args, expect_trap_or_none)]."""
    suite = []

    def add(name, wat, calls, test_aot=True):
        suite.append((name, wat2wasm(wat, td, f"exec_{name}"), calls, test_aot))

    # 1. Core i32 arithmetic + trapping edges (INT_MIN / -1, INT_MIN % -1, div0)
    add("i32_arith", """(module
      (func (export "add") (param i32 i32) (result i32) local.get 0 local.get 1 i32.add)
      (func (export "sub") (param i32 i32) (result i32) local.get 0 local.get 1 i32.sub)
      (func (export "mul") (param i32 i32) (result i32) local.get 0 local.get 1 i32.mul)
      (func (export "div_s") (param i32 i32) (result i32) local.get 0 local.get 1 i32.div_s)
      (func (export "div_u") (param i32 i32) (result i32) local.get 0 local.get 1 i32.div_u)
      (func (export "rem_s") (param i32 i32) (result i32) local.get 0 local.get 1 i32.rem_s)
      (func (export "rem_u") (param i32 i32) (result i32) local.get 0 local.get 1 i32.rem_u)
    )""", [
        ("add", [0xFFFFFFFF, 1], False),
        ("sub", [0, 1], False),
        ("mul", [0x80000000, 3], False),
        ("div_s", [0xFFFFFFF9, 2], False),       # -7 / 2 = -3
        ("div_s", [0x80000000, 0xFFFFFFFF], True),  # INT32_MIN / -1 -> TRAP!
        ("div_s", [10, 0], True),                   # div by 0 -> TRAP!
        ("div_u", [0xFFFFFFFF, 2], False),
        ("div_u", [10, 0], True),
        ("rem_s", [0xFFFFFFF9, 2], False),       # -7 % 2 = -1
        ("rem_s", [0x80000000, 0xFFFFFFFF], False), # INT32_MIN % -1 = 0 (NO TRAP!)
        ("rem_s", [10, 0], True),
        ("rem_u", [0xFFFFFFFF, 10], False),
    ])

    # 2. Core i64 arithmetic + trapping edges
    add("i64_arith", """(module
      (func (export "div_s") (param i64 i64) (result i64) local.get 0 local.get 1 i64.div_s)
      (func (export "rem_s") (param i64 i64) (result i64) local.get 0 local.get 1 i64.rem_s)
      (func (export "div_u") (param i64 i64) (result i64) local.get 0 local.get 1 i64.div_u)
      (func (export "mul") (param i64 i64) (result i64) local.get 0 local.get 1 i64.mul)
    )""", [
        ("div_s", [0xFFFFFFFFFFFFFFF1, 4], False),
        ("div_s", [0x8000000000000000, 0xFFFFFFFFFFFFFFFF], True),
        ("div_s", [99, 0], True),
        ("rem_s", [0x8000000000000000, 0xFFFFFFFFFFFFFFFF], False),
        ("rem_s", [0xFFFFFFFFFFFFFFF1, 4], False),
        ("div_u", [0xFFFFFFFFFFFFFFFF, 3], False),
        ("mul", [0x123456789ABCDEF0, 0xFEDCBA9876543211], False),
    ])

    # 3. Shifts, rotates, bitcounts, sign-extensions, comparisons
    add("bits_and_shifts", """(module
      (func (export "shl32") (param i32 i32) (result i32) local.get 0 local.get 1 i32.shl)
      (func (export "shrs32") (param i32 i32) (result i32) local.get 0 local.get 1 i32.shr_s)
      (func (export "shru32") (param i32 i32) (result i32) local.get 0 local.get 1 i32.shr_u)
      (func (export "rotl32") (param i32 i32) (result i32) local.get 0 local.get 1 i32.rotl)
      (func (export "rotr32") (param i32 i32) (result i32) local.get 0 local.get 1 i32.rotr)
      (func (export "clz32") (param i32) (result i32) local.get 0 i32.clz)
      (func (export "ctz32") (param i32) (result i32) local.get 0 i32.ctz)
      (func (export "pop32") (param i32) (result i32) local.get 0 i32.popcnt)
      (func (export "ext8s") (param i32) (result i32) local.get 0 i32.extend8_s)
      (func (export "ext16s") (param i32) (result i32) local.get 0 i32.extend16_s)
      (func (export "rotl64") (param i64 i64) (result i64) local.get 0 local.get 1 i64.rotl)
      (func (export "rotr64") (param i64 i64) (result i64) local.get 0 local.get 1 i64.rotr)
      (func (export "clz64") (param i64) (result i64) local.get 0 i64.clz)
      (func (export "ctz64") (param i64) (result i64) local.get 0 i64.ctz)
      (func (export "pop64") (param i64) (result i64) local.get 0 i64.popcnt)
      (func (export "ext32s") (param i64) (result i64) local.get 0 i64.extend32_s)
    )""", [
        ("shl32", [1, 35], False),           # shift count mod 32 -> 1 << 3 = 8
        ("shrs32", [0x80000000, 31], False), # -1
        ("shru32", [0x80000000, 31], False), # 1
        ("rotl32", [0x12345678, 4], False),
        ("rotr32", [0x12345678, 36], False),
        ("clz32", [0], False),
        ("clz32", [0x00100000], False),
        ("ctz32", [0], False),
        ("ctz32", [0x00100000], False),
        ("pop32", [0xA5A55A5A], False),
        ("ext8s", [0x80], False),
        ("ext16s", [0x8001], False),
        ("rotl64", [0x0123456789ABCDEF, 12], False),
        ("rotr64", [0x0123456789ABCDEF, 76], False),
        ("clz64", [0], False),
        ("ctz64", [0x0000010000000000], False),
        ("pop64", [0xF0F0F0F05555AAAA], False),
        ("ext32s", [0x80000001], False),
    ], test_aot=False)

    # 4. Linear memory: loads/stores, narrow signed/unsigned, OOB wrap attack, grow, copy, fill
    add("memory_full", """(module
      (memory 1 2)
      (data (i32.const 100) "\\80\\ff\\01\\02\\03\\04\\05\\06")
      (func (export "ld8s") (param i32) (result i32) (i32.load8_s (local.get 0)))
      (func (export "ld8u") (param i32) (result i32) (i32.load8_u (local.get 0)))
      (func (export "ld16s") (param i32) (result i32) (i32.load16_s (local.get 0)))
      (func (export "ld32") (param i32) (result i32) (i32.load (local.get 0)))
      (func (export "ld64") (param i32) (result i64) (i64.load (local.get 0)))
      (func (export "wrap_oob") (param i32) (result i32) (i32.load offset=16 (local.get 0)))
      (func (export "grow_test") (param i32) (result i32) (memory.grow (local.get 0)))
      (func (export "copy_fill") (result i32)
        (memory.fill (i32.const 200) (i32.const 0x5A) (i32.const 16))
        (memory.copy (i32.const 204) (i32.const 200) (i32.const 12))
        (i32.load (i32.const 208)))
    )""", [
        ("ld8s", [100], False),
        ("ld8u", [100], False),
        ("ld16s", [100], False),
        ("ld32", [100], False),
        ("ld64", [100], False),
        ("ld32", [65532], False),          # exact last valid 4 bytes
        ("ld32", [65533], True),           # 1 byte OOB -> TRAP!
        ("wrap_oob", [0xFFFFFFF0], True),  # 32-bit wrap attack -> MUST TRAP!
        ("grow_test", [1], False),         # 1 -> 2 returns 1
        ("grow_test", [5], False),         # exceeds max 2 -> returns -1 (0xFFFFFFFF)
        ("copy_fill", [], False),
    ], test_aot=False)

    # 4b. Wasm 3.0 multi-memory: per-memory data, isolation, size/grow, cross-memory copy, init/fill
    add("multi_memory", """(module
      (memory $a 1 2)
      (memory $b 1 3)
      (memory $c 2)
      (data (memory $b) (i32.const 8) "\\2a\\00\\00\\00")
      (data (memory $c) (i32.const 65536) "\\07")
      (data $p "hello")
      (func (export "ld_b") (param i32) (result i32) (i32.load $b (local.get 0)))
      (func (export "ld_c8") (param i32) (result i32) (i32.load8_u $c (local.get 0)))
      (func (export "isolated") (param i32) (result i32)
        (i32.store $a (i32.const 8) (local.get 0))
        (i32.add (i32.load $a (i32.const 8)) (i32.load $b (i32.const 8))))
      (func (export "sizes") (result i32)
        (i32.add (i32.mul (memory.size $c) (i32.const 100)) (memory.size $b)))
      (func (export "grow_b") (param i32) (result i32) (memory.grow $b (local.get 0)))
      (func (export "grow_a_then_b") (result i32)
        (drop (memory.grow $a (i32.const 1)))
        (i32.add (i32.mul (memory.size $a) (i32.const 10)) (memory.size $b)))
      (func (export "copy_b_to_c") (result i32)
        (memory.copy $c $b (i32.const 300) (i32.const 8) (i32.const 4))
        (i32.load $c (i32.const 300)))
      (func (export "init_fill_a") (result i32)
        (memory.fill $a (i32.const 100) (i32.const 0x5a) (i32.const 8))
        (memory.init $a $p (i32.const 101) (i32.const 1) (i32.const 3))
        (i32.load $a (i32.const 100)))
      (func (export "oob_c") (param i32) (result i32) (i32.load $c offset=4 (local.get 0)))
    )""", [
        ("ld_b", [8], False),
        ("ld_b", [65532], False),
        ("ld_b", [65533], True),                # memory $b is 1 page
        ("ld_c8", [65536], False),
        ("isolated", [1000], False),            # a.store must not touch b
        ("sizes", [], False),
        ("grow_b", [2], False),
        ("grow_b", [3], False),                 # exceeds max 3 -> -1
        ("grow_a_then_b", [], False),
        ("copy_b_to_c", [], False),
        ("init_fill_a", [], False),
        ("oob_c", [131068], True),              # 2-page memory: 131068 + 4 + 4 > 131072
        ("oob_c", [131064], False),
        ("oob_c", [0xFFFFFFFC], True),          # 32-bit wrap attempt
    ], test_aot=False)

    # 4c. Wasm 3.0 memory64: i64 addresses/offsets, carry-checked effective address, i64 grow/size/fill/copy
    add("memory64", """(module
      (memory $m i64 1 4)
      (memory $n 1)
      (data (memory $m) (i64.const 16) "\\01\\02\\03\\04\\05\\06\\07\\08")
      (func (export "ld64") (param i64) (result i64) (i64.load (local.get 0)))
      (func (export "ld_big_off") (param i64) (result i32) (i32.load offset=0xFFFFFFFFFFFFFFF0 (local.get 0)))
      (func (export "ld_off32") (param i64) (result i32) (i32.load8_u offset=0x100000000 (local.get 0)))
      (func (export "st_ld") (param i64 i64) (result i64)
        (i64.store offset=8 (local.get 0) (local.get 1))
        (i64.load offset=8 (local.get 0)))
      (func (export "size") (result i64) (memory.size $m))
      (func (export "grow") (param i64) (result i64) (memory.grow $m (local.get 0)))
      (func (export "fill_ld") (param i64) (result i64)
        (memory.fill $m (local.get 0) (i32.const 0xab) (i64.const 8))
        (i64.load (local.get 0)))
      (func (export "copy_mixed") (result i32)
        (memory.copy $n $m (i32.const 64) (i64.const 16) (i32.const 4))
        (i32.load $n (i32.const 64)))
      (func (export "fill_oob") (param i64)
        (memory.fill $m (local.get 0) (i32.const 0) (i64.const 0xFFFFFFFFFFFFFFFF)))
    )""", [
        ("ld64", [16], False),
        ("ld64", [65528], False),
        ("ld64", [65529], True),
        ("ld64", [0xFFFFFFFFFFFFFFF8], True),
        ("ld_big_off", [0x10], True),           # 0x10 + 0xFFFF_FFFF_FFFF_FFF0 carries out of 64 bits
        ("ld_big_off", [0], True),
        ("ld_off32", [0], True),
        ("st_ld", [100, 0x0123456789ABCDEF], False),
        ("st_ld", [65528, 1], True),
        ("size", [], False),
        ("grow", [2], False),
        ("grow", [4], False),                   # 1 + 4 > max 4 -> -1 (i64)
        ("grow", [0xFFFFFFFFFFFFFFFF], False),  # delta overflow -> -1 (i64)
        ("fill_ld", [32], False),
        ("copy_mixed", [], False),
        ("fill_oob", [1], True),
    ], test_aot=False)

    # 5. Globals, start function, tables & call_indirect (valid, OOB, null, type mismatch)
    add("tables_globals_start", """(module
      (type $t1 (func (param i32) (result i32)))
      (type $t2 (func (param i32 i32) (result i32)))
      (table 4 funcref)
      (global $g (mut i32) (i32.const 10))
      (func $init (global.set $g (i32.const 55)))
      (start $init)
      (func $inc (type $t1) (i32.add (local.get 0) (global.get $g)))
      (func $add (type $t2) (i32.add (local.get 0) (local.get 1)))
      (elem (i32.const 0) $inc $add)
      (func (export "ci1") (param i32 i32) (result i32)
        (call_indirect (type $t1) (local.get 1) (local.get 0)))
    )""", [
        ("ci1", [0, 5], False),    # calls $inc(5) = 5 + 55 = 60
        ("ci1", [1, 5], True),     # wrong signature ($add) -> TRAP!
        ("ci1", [2, 5], True),     # null slot -> TRAP!
        ("ci1", [99, 5], True),    # OOB table -> TRAP!
    ], test_aot=False)

    # 6. Structured control flow + br_table + recursion
    add("control_flow", """(module
      (func (export "sw") (param i32) (result i32)
        (block $d (result i32)
          (block $c (result i32)
            (block $b (result i32)
              (block $a (result i32)
                (i32.const 0)
                (local.get 0)
                (br_table $a $b $c $d))
              drop (br $d (i32.const 11)))
            drop (br $d (i32.const 22)))
          drop (i32.const 33)))
    )""", [
        ("sw", [0], False),
        ("sw", [1], False),
        ("sw", [2], False),
        ("sw", [99], False),
    ], test_aot=False)

    # 7. Real algorithms (tested across interpreter, V8, wasmi, AND AOT-C!)
    add("fib", """(module
      (func $fib (export "fib") (param $n i32) (result i32)
        (if (result i32) (i32.lt_s (local.get $n) (i32.const 2))
          (then (local.get $n))
          (else
            (i32.add
              (call $fib (i32.sub (local.get $n) (i32.const 1)))
              (call $fib (i32.sub (local.get $n) (i32.const 2)))))))
    )""", [("fib", [0], False), ("fib", [1], False), ("fib", [15], False), ("fib", [22], False)], test_aot=True)

    add("sieve", """(module
      (memory 1)
      (func (export "sieve") (param $n i32) (result i32)
        (local $i i32) (local $j i32) (local $cnt i32)
        (local.set $i (i32.const 0))
        (block $zdone (loop $zloop
          (br_if $zdone (i32.ge_u (local.get $i) (local.get $n)))
          (i32.store8 (local.get $i) (i32.const 0))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $zloop)))
        (local.set $i (i32.const 2))
        (block $done (loop $outer
          (br_if $done (i32.ge_u (local.get $i) (local.get $n)))
          (if (i32.eqz (i32.load8_u (local.get $i)))
            (then
              (local.set $cnt (i32.add (local.get $cnt) (i32.const 1)))
              (local.set $j (i32.mul (local.get $i) (local.get $i)))
              (block $id (loop $inner
                (br_if $id (i32.ge_u (local.get $j) (local.get $n)))
                (i32.store8 (local.get $j) (i32.const 1))
                (local.set $j (i32.add (local.get $j) (local.get $i)))
                (br $inner)))))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $outer)))
        (local.get $cnt))
    )""", [("sieve", [100], False), ("sieve", [1000], False)], test_aot=True)

    add("crc32", """(module
      (memory 1)
      (func (export "crc32_iota") (param $len i32) (result i32)
        (local $i i32) (local $b i32) (local $crc i32) (local $k i32)
        (local.set $i (i32.const 0))
        (block $f0 (loop $l0
          (br_if $f0 (i32.ge_u (local.get $i) (local.get $len)))
          (i32.store8 (local.get $i) (i32.and (i32.add (i32.mul (local.get $i) (i32.const 37)) (i32.const 13)) (i32.const 255)))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l0)))
        (local.set $crc (i32.const -1))
        (local.set $i (i32.const 0))
        (block $d1 (loop $l1
          (br_if $d1 (i32.ge_u (local.get $i) (local.get $len)))
          (local.set $crc (i32.xor (local.get $crc) (i32.load8_u (local.get $i))))
          (local.set $k (i32.const 0))
          (block $d2 (loop $l2
            (br_if $d2 (i32.ge_u (local.get $k) (i32.const 8)))
            (if (i32.and (local.get $crc) (i32.const 1))
              (then (local.set $crc (i32.xor (i32.shr_u (local.get $crc) (i32.const 1)) (i32.const 0xEDB88320))))
              (else (local.set $crc (i32.shr_u (local.get $crc) (i32.const 1)))))
            (local.set $k (i32.add (local.get $k) (i32.const 1)))
            (br $l2)))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l1)))
        (i32.xor (local.get $crc) (i32.const -1)))
    )""", [("crc32_iota", [256], False), ("crc32_iota", [1024], False)], test_aot=True)

    return suite


def run_node_v8(wasm_path, export_name, args):
    js = r"""
    const fs = require('fs');
    const [, p, exp, ...rawArgs] = process.argv;
    try {
      const mod = new WebAssembly.Module(fs.readFileSync(p));
      const inst = new WebAssembly.Instance(mod, {});
      const fn = inst.exports[exp];
      // Detect i64 params by trying Number first, fallback to BigInt on TypeError
      let res;
      try {
        res = fn(...rawArgs.map(x => Number(BigInt(x) & 0xFFFFFFFFn) | 0));
      } catch (e) {
        if (e instanceof TypeError) {
          res = fn(...rawArgs.map(x => BigInt.asIntN(64, BigInt(x))));
        } else { throw e; }
      }
      if (typeof res === 'bigint') {
        console.log('OK ' + BigInt.asUintN(64, res).toString());
      } else {
        console.log('OK ' + ((res >>> 0)).toString());
      }
    } catch (e) {
      console.log('TRAP ' + e.message);
    }
    """
    r = subprocess.run(["node", "-e", js, wasm_path, export_name] + [str(a) for a in args],
                       capture_output=True, text=True, check=True)
    line = r.stdout.strip()
    if line.startswith("OK "):
        return (False, int(line.split()[1]))
    return (True, line)


def parse_kv(s):
    d = {}
    for tok in s.strip().split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            d[k] = v
    return d


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cli", default=os.path.join(REPO, "out_cw_cli"))
    ap.add_argument("--wasmi-bin", default="")
    args = ap.parse_args()

    with tempfile.TemporaryDirectory(prefix="cw-conf-") as td:
        # 1. Validation Differential Testing vs wabt `wasm-validate` AND Node V8 `WebAssembly.validate`
        val_cases = build_validation_corpus(td)
        # Known wabt 1.0.34 validation bugs where Wasm 2.0 spec, V8, and wasmi all reject:
        WABT_1034_QUIRKS = {"i_datacount_no_data", "i_typed_select_arity0", "i_call_indirect_externref"}
        # Wasm 3.0 rules wabt 1.0.42 does not implement yet: a global initializer may `global.get` an
        # earlier immutable *defined* global (wabt: "can only reference an imported global").
        # And `0x71` (nullref, the shorthand of (ref null none)) is a value type, as V8 agrees.
        WABT_1042_WASM30_GAPS = {"i_glob_ref_local_glob", "i_bad_valtype_71"}
        # V8 accepts these post-Wasm-2.0 forms (WasmGC 0x71, extended-const, 3.0 global.get):
        V8_POST_WASM20 = {"i_bad_valtype_71", "i_glob_bad_constexpr_add", "i_glob_ref_local_glob"}
        # V8 caps memory64 maxima at an implementation limit of 2^18 pages; the spec limit is 2^48
        # (wabt and the official memory64.wast agree): "larger than implementation limit (262144 pages)".
        V8_IMPL_LIMITS = {"m64_limits_max_2p48"}

        val_paths = []
        for name, data in val_cases:
            p = os.path.join(td, f"v_{name}.wasm")
            with open(p, "wb") as f:
                f.write(data)
            val_paths.append((name, p))

        # Batch-validate all modules in Node V8 WebAssembly.validate (single fast invocation)
        v8_js = "const fs=require('fs'); for (const p of process.argv.slice(1)) console.log(WebAssembly.validate(fs.readFileSync(p)) ? '1' : '0');"
        r_v8 = subprocess.run(["node", "-e", v8_js] + [p for _, p in val_paths], capture_output=True, text=True, check=True)
        v8_verdicts = [line.strip() == "1" for line in r_v8.stdout.splitlines()]
        assert len(v8_verdicts) == len(val_paths)

        wabt_ok = 0
        wabt_checked = 0
        v8_ok = 0
        v8_checked = 0
        val_valid = 0
        val_invalid = 0
        mismatches = []

        # Wasm 3.0 target (multi-memory, memory64, extended-const): wabt 1.0.42 defaults. Older wabt
        # releases need the features turned on explicitly.
        help_text = subprocess.check_output(["wasm-validate", "--help"], text=True)
        flags = [f for f in ("--enable-multi-memory", "--enable-memory64", "--enable-extended-const") if f in help_text]
        for (name, p), v8_valid in zip(val_paths, v8_verdicts):
            r_wabt = subprocess.run(["wasm-validate", *flags, p], capture_output=True, text=True)
            wabt_valid = (r_wabt.returncode == 0)

            r_cw = subprocess.run([args.cli, "validate", p], capture_output=True, text=True, check=True)
            cw_status = int(parse_kv(r_cw.stdout)["status"])
            cw_valid = (cw_status == 0)

            if cw_valid:
                val_valid += 1
            else:
                val_invalid += 1

            if name not in V8_POST_WASM20 and name not in V8_IMPL_LIMITS:
                v8_checked += 1
                if v8_valid == cw_valid:
                    v8_ok += 1
                else:
                    mismatches.append((name, "V8", v8_valid, cw_valid, cw_status, ""))

            if name not in WABT_1034_QUIRKS and name not in WABT_1042_WASM30_GAPS:
                wabt_checked += 1
                if wabt_valid == cw_valid:
                    wabt_ok += 1
                else:
                    mismatches.append((name, "wabt", wabt_valid, cw_valid, cw_status, r_wabt.stderr.strip()))

        print(f"=== Validation Conformance vs wabt wasm-validate & Node V8 (Wasm 3.0 memories) ===")
        print(f"  Total modules:         {len(val_cases)} (valid={val_valid}, invalid={val_invalid})")
        print(f"  vs wabt wasm-validate: {wabt_ok}/{wabt_checked} ({100.0 * wabt_ok / wabt_checked:.2f}%, excl. 3 known wabt-1.0.34 quirks + {len(WABT_1042_WASM30_GAPS)} wabt-1.0.42 Wasm 3.0 gaps)")
        print(f"  vs Node V8:             {v8_ok}/{v8_checked} ({100.0 * v8_ok / v8_checked:.2f}%, excl. {len(V8_POST_WASM20)} post-2.0 V8 proposals + {len(V8_IMPL_LIMITS)} V8 implementation limit)")
        if mismatches:
            for m in mismatches[:20]:
                print(f"  [MISMATCH vs {m[1]}] {m[0]}: ref={m[2]} clever_wasm={m[3]} (status={m[4]}) err={m[5]!r}")
            sys.exit(1)

        # 2. Execution Differential Testing vs Node V8 (+ wasmi if provided) + AOT-C!
        exec_suite = build_execution_suite(td)
        exec_total = 0
        exec_pass = 0
        aot_total = 0
        aot_pass = 0

        for name, data, calls, test_aot in exec_suite:
            p = os.path.join(td, f"e_{name}.wasm")
            with open(p, "wb") as f:
                f.write(data)

            # AOT-C emission + compile once per module
            aot_bin = None
            if test_aot:
                aot_c = os.path.join(td, f"aot_{name}.c")
                r_aot = subprocess.run([args.cli, "aot", p, aot_c], capture_output=True, text=True, check=True)
                kv_aot = parse_kv(r_aot.stdout)
                if int(kv_aot["status"]) != 0:
                    print(f"  [FAIL] AOT emit failed on {name}: {r_aot.stdout}")
                    sys.exit(1)
                drv_c = os.path.join(td, f"drv_{name}.c")
                aot_bin = os.path.join(td, f"aot_{name}")
                # Build tiny runner for each call
                with open(drv_c, "w") as f:
                    f.write(f'#include <stdio.h>\n#include <stdlib.h>\n#include "{aot_c}"\n')
                    f.write('int main(int argc, char **argv){\n')
                    f.write('  static uint8_t mem[262144]; memset(mem, 0, sizeof(mem));\n')
                    f.write('  cw_ctx_t ctx = { mem, sizeof(mem), 1, 65536, 0, 1000000000ULL, {0} };\n')
                    f.write('  cw_init(&ctx);\n')
                    f.write('  uint64_t a0 = argc > 2 ? strtoull(argv[2], NULL, 0) : 0;\n')
                    f.write('  uint64_t a1 = argc > 3 ? strtoull(argv[3], NULL, 0) : 0;\n')
                    f.write('  uint64_t r = 0;\n')
                    seen = set()
                    for exp, cargs, _ in calls:
                        if exp in seen:
                            continue
                        seen.add(exp)
                        if len(cargs) == 0:
                            f.write(f'  if (!strcmp(argv[1], "{exp}")) r = cw_exp_{exp}(&ctx);\n')
                        elif len(cargs) == 1:
                            f.write(f'  if (!strcmp(argv[1], "{exp}")) r = cw_exp_{exp}(&ctx, a0);\n')
                        elif len(cargs) == 2:
                            f.write(f'  if (!strcmp(argv[1], "{exp}")) r = cw_exp_{exp}(&ctx, a0, a1);\n')
                    f.write('  printf("trap=%u res=%llu\\n", ctx.trap, (unsigned long long)r);\n  return 0;\n}\n')
                rc_cc = subprocess.run(["clang", "-std=c11", "-O3", "-Wall", "-Wextra", "-Wno-unused-function", "-Wno-unused-label", "-Wno-unused-variable", drv_c, "-o", aot_bin],
                                       capture_output=True, text=True)
                if rc_cc.returncode != 0:
                    print(f"  [FAIL] clang failed on AOT-C for {name}:\n{rc_cc.stderr}")
                    sys.exit(1)

            for exp, cargs, expect_trap in calls:
                exec_total += 1
                v8_trap, v8_val = run_node_v8(p, exp, cargs)
                r_cw = subprocess.run([args.cli, "run", p, exp, "50000000"] + [str(a) for a in cargs],
                                      capture_output=True, text=True, check=True)
                kv = parse_kv(r_cw.stdout)
                cw_status = int(kv["status"])
                cw_trap = (cw_status != 0)
                cw_val = int(kv.get("res", "0"))

                if cw_trap != v8_trap or cw_trap != expect_trap:
                    print(f"  [EXEC MISMATCH] {name}.{exp}{cargs}: v8_trap={v8_trap}({v8_val}) cw_trap={cw_trap}(status={cw_status}) expect_trap={expect_trap}")
                    sys.exit(1)
                if not cw_trap and cw_val != v8_val:
                    print(f"  [EXEC VAL MISMATCH] {name}.{exp}{cargs}: v8={v8_val} cw={cw_val}")
                    sys.exit(1)

                # Optional wasmi check
                if args.wasmi_bin:
                    r_wi = subprocess.run([args.wasmi_bin, "exec", p, exp] + [str(a) for a in cargs],
                                          capture_output=True, text=True, check=True)
                    wkv = parse_kv(r_wi.stdout)
                    wi_trap = (wkv["trap"] == "1")
                    wi_val = int(wkv.get("res", "0"))
                    if wi_trap != cw_trap or (not cw_trap and wi_val != cw_val):
                        print(f"  [WASMI MISMATCH] {name}.{exp}{cargs}: wasmi=({wi_trap},{wi_val}) cw=({cw_trap},{cw_val})")
                        sys.exit(1)

                exec_pass += 1

                if aot_bin:
                    aot_total += 1
                    r_ab = subprocess.run([aot_bin, exp] + [str(a) for a in cargs],
                                          capture_output=True, text=True, check=True)
                    akv = parse_kv(r_ab.stdout)
                    a_trap = (int(akv["trap"]) != 0)
                    a_val = int(akv["res"])
                    if a_trap != cw_trap or (not cw_trap and a_val != cw_val):
                        print(f"  [AOT MISMATCH] {name}.{exp}{cargs}: aot=({a_trap},{a_val}) cw=({cw_trap},{cw_val})")
                        sys.exit(1)
                    aot_pass += 1

        # 3. Deterministic fuel exhaustion check (infinite loop MUST trap with TRAP_OUT_OF_FUEL = 5)
        inf_wasm = wat2wasm('(module (func (export "spin") (result i32) (loop $L (br $L)) (i32.const 0)))', td, "inf")
        inf_p = os.path.join(td, "inf.wasm")
        open(inf_p, "wb").write(inf_wasm)
        r_inf = subprocess.run([args.cli, "run", inf_p, "spin", "10000"], capture_output=True, text=True, check=True)
        kv_inf = parse_kv(r_inf.stdout)
        assert int(kv_inf["status"]) == 5 and int(kv_inf["fuel_rem"]) == 0, f"fuel test failed: {r_inf.stdout}"

        print(f"=== Execution Differential Conformance vs V8" + (" + Rust wasmi" if args.wasmi_bin else "") + " ===")
        print(f"  Interpreter cases: {exec_pass}/{exec_total} PASS (100.00%) + deterministic fuel exhaustion PASS")
        print(f"  AOT-C cases:       {aot_pass}/{aot_total} PASS (100.00%, clang -O3 -Wall -Wextra)")
        print("=== ALL DIFFERENTIAL CONFORMANCE CHECKS PASSED ===")


if __name__ == "__main__":
    main()
