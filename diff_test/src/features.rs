use crate::{Observation, Result, corpus::Case};

// Match only the documented loader statuses for these four optional examples.
// A future implementation that executes an example must produce its golden value.
pub fn known_clever_limit(name: &str, error: &(dyn std::error::Error + 'static)) -> bool {
    let Some(clever_runtime::Status("load", code)) = error.downcast_ref::<clever_runtime::Status>()
    else {
        return false;
    };
    matches!(
        (name, *code),
        ("float_nan", 24) | ("memory64", 111) | ("simd" | "tail_call", 132)
    )
}

// Ordinary feature examples supplement the corpus shared by all engines.
pub fn examples() -> Result<Vec<Case>> {
    let examples = [
        (
            "memory64",
            r#"(module (memory i64 1)
            (func (export "run") (param i32) (result i32)
                i64.const 16 local.get 0 i32.store
                i64.const 16 i32.load))"#,
            37,
            37,
        ),
        (
            "tail_call",
            r#"(module (func $inc (param i32) (result i32)
                local.get 0 i32.const 1 i32.add)
            (func (export "run") (param i32) (result i32)
                local.get 0 return_call $inc))"#,
            41,
            42,
        ),
        (
            "simd",
            r#"(module (func (export "run") (param i32) (result i32)
                local.get 0 i16x8.splat
                v128.const i16x8 10 11 12 13 14 15 16 17
                i8x16.narrow_i16x8_u
                v128.const i32x4 0 0 0 0
                i8x16.shuffle 8 0 1 2 3 4 5 6 7 9 10 11 12 13 14 15
                i32x4.extract_lane 0))"#,
            300,
            0xffff_ff0a,
        ),
        (
            "float_nan",
            r#"(module (func (export "run") (param i32) (result i32)
                local.get 0 f32.convert_i32_s f32.sqrt
                i32.reinterpret_f32 i32.const 0x7fffffff i32.and))"#,
            -1,
            0x7fc0_0000,
        ),
    ];
    examples
        .into_iter()
        .map(|(name, wat, arg, expected)| {
            Ok(Case {
                name,
                bytes: wat::parse_str(wat)?,
                inputs: vec![(arg, Observation::Value(expected))],
            })
        })
        .collect()
}
