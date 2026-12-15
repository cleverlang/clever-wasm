# clever-wasm official spec conformance (Wasm 2.0 + multi-memory + memory64)

- **date**: `2026-12-16 01:41:37 +04`
- **clever_wasm_commit**: `ea71cb28e961`
- **clever_wasm_dirty**: `True`
- **spec_dir**: `/tmp/wasm-spec-bench/spec/test/core`
- **spec_commit**: `c92c47a [js-api] Use lowercase js/string for the string builtin set`
- **wast2json**: `1.0.42`
- **seconds**: `4.5`

| Suite | .wast | pass | fail (in scope) | fail (out-of-scope proposal) | skip | interp≠JIT | calls (native) | modules (JIT-compiled) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `multi-memory` | 41 | 626 | 0 | 0 | 142 | 0 | 654 (9) | 60 (12) |
| `memory64` | 26 | 6169 | 0 | 173 | 1169 | 0 | 5934 (4396) | 153 (27) |
| `core` | 97 | 17966 | 209 | 98 | 987 | 0 | 16012 (15887) | 922 (922) |

## `multi-memory` by assertion kind

| kind | pass | fail | fail (out of scope) | skip |
|---|---:|---:|---:|---:|
| assert_return | 372 | 0 | 0 | 112 |
| assert_trap | 237 | 0 | 0 | 1 |
| assert_invalid | 2 | 0 | 0 | 0 |
| assert_malformed | 2 | 0 | 0 | 0 |
| assert_uninstantiable | 13 | 0 | 0 | 7 |
| assert_unlinkable | 0 | 0 | 0 | 22 |

| kind | outcome | reason | count |
|---|---|---|---:|
| assert_return | skip | `cross_module_import` | 99 |
| assert_unlinkable | skip | `linking` | 22 |
| assert_return | skip | `cross_module_state` | 13 |
| assert_uninstantiable | skip | `cross_module_import` | 6 |
| action | skip | `cross_module_import` | 4 |
| assert_trap | skip | `cross_module_import` | 1 |
| assert_uninstantiable | skip | `unsupported_import:global` | 1 |

## `memory64` by assertion kind

| kind | pass | fail | fail (out of scope) | skip |
|---|---:|---:|---:|---:|
| assert_return | 5145 | 0 | 135 | 334 |
| assert_trap | 710 | 0 | 38 | 746 |
| assert_invalid | 313 | 0 | 0 | 0 |
| assert_malformed | 1 | 0 | 0 | 59 |
| assert_unlinkable | 0 | 0 | 0 | 30 |

| kind | outcome | reason | count |
|---|---|---|---:|
| assert_trap | skip | `cross_module_import` | 746 |
| assert_return | skip | `cross_module_import` | 334 |
| assert_return | fail_out_of_scope:table64 | `module_load_failed((111, 111))` | 135 |
| assert_malformed | skip | `text_format` | 59 |
| assert_trap | fail_out_of_scope:table64 | `module_load_failed((111, 111))` | 38 |
| assert_unlinkable | skip | `linking` | 30 |
| action | skip | `cross_module_import` | 18 |
| action | fail_out_of_scope:table64 | `module_load_failed((111, 111))` | 9 |

wast2json could not convert (not scored): `table_init64.wast`

## `core` by assertion kind

| kind | pass | fail | fail (out of scope) | skip |
|---|---:|---:|---:|---:|
| assert_return | 15485 | 193 | 93 | 188 |
| assert_trap | 468 | 16 | 5 | 26 |
| assert_exhaustion | 13 | 0 | 0 | 0 |
| assert_invalid | 1270 | 0 | 0 | 4 |
| assert_malformed | 708 | 0 | 0 | 616 |
| assert_uninstantiable | 22 | 0 | 0 | 13 |
| assert_unlinkable | 0 | 0 | 0 | 140 |

| kind | outcome | reason | count |
|---|---|---|---:|
| assert_malformed | skip | `text_format` | 616 |
| assert_return | fail | `module_load_failed((110, 110))` | 161 |
| assert_unlinkable | skip | `linking` | 140 |
| assert_return | fail_out_of_scope:gc_types | `module_load_failed((109, 109))` | 93 |
| assert_return | skip | `cross_module_import` | 75 |
| assert_return | skip | `unsupported_import:global` | 69 |
| assert_return | fail | `module_load_failed((109, 109))` | 31 |
| assert_return | skip | `cross_module_state` | 28 |
| assert_trap | fail | `module_load_failed((132, 132))` | 15 |
| assert_trap | skip | `cross_module_import` | 12 |
| assert_return | skip | `action_get` | 11 |
| assert_uninstantiable | skip | `cross_module_import` | 8 |
| assert_trap | skip | `cross_module_state` | 6 |
| assert_trap | skip | `unsupported_import:table` | 6 |
| assert_return | skip | `unsupported_import:table` | 5 |
| assert_trap | fail_out_of_scope:gc_types | `module_load_failed((109, 109))` | 5 |
| assert_invalid | skip | `text_format` | 4 |
| assert_uninstantiable | skip | `unsupported_import:table` | 4 |
| action | fail_out_of_scope:gc_types | `module_load_failed((109, 109))` | 2 |
| action | skip | `cross_module_import` | 2 |
| assert_trap | skip | `unsupported_import:global` | 2 |
| assert_return | fail | `wrong_result` | 1 |
| assert_trap | fail | `module_load_failed((109, 109))` | 1 |
| assert_uninstantiable | skip | `unsupported_import:global` | 1 |

wast2json could not convert (not scored): `annotations.wast`, `call_indirect.wast`, `names.wast`, `ref_null.wast`, `return_call_indirect.wast`, `type-canon.wast`, `type-equivalence.wast`, `type-rec.wast`

In-scope failing files: `br_table.wast` (161), `call_ref.wast` (3), `return_call_ref.wast` (35), `select.wast` (1), `unreached-valid.wast` (9)

**Gate (multi-memory,memory64)**: PASS — 0 in-scope failures and 0 interpreter/JIT disagreements required.
