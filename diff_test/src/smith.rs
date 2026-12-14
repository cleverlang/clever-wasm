//! Whole wasm-smith modules that move integer values among locals and globals.
//! Smith can also insert XORs into mutable globals when discarding operands.
use crate::{Observation, Result, corpus::Case};
use arbitrary::Unstructured;
use std::sync::LazyLock;
use wasm_smith::{Config, InstructionKind, InstructionKinds};
use wasmparser::{FunctionBody, Operator, Parser, Payload};

static INTERFACE: LazyLock<Vec<u8>> = LazyLock::new(|| {
    wat::parse_str(
        r#"(module
        (global (export "constant") i32 (i32.const 0))
        (func (export "run") (param i32) (result i32) local.get 0))"#,
    )
    .expect("valid module interface")
});

pub fn entropy(seed: u32) -> [u8; 256] {
    let mut bytes = [0; 256];
    let mut state = u64::from(seed) + 1;
    let (chunks, _) = bytes.as_chunks_mut::<8>();
    for chunk in chunks {
        state = state.wrapping_mul(6364136223846793005).wrapping_add(1);
        *chunk = state.to_le_bytes();
    }
    bytes
}

fn model(body: &FunctionBody<'_>, globals: &mut [u64], arg: i32) -> Result<u32> {
    let mut stack = Vec::new();
    let mut locals = vec![u64::from(arg as u32)];
    for group in body.get_locals_reader()? {
        let (count, _) = group?;
        locals.resize(locals.len() + count as usize, 0);
    }
    for op in body.get_operators_reader()? {
        match op? {
            Operator::LocalGet { local_index } => stack.push(locals[local_index as usize]),
            Operator::LocalSet { local_index } => {
                locals[local_index as usize] = stack.pop().ok_or("empty stack at local.set")?;
            }
            Operator::LocalTee { local_index } => {
                locals[local_index as usize] = *stack.last().ok_or("empty stack at local.tee")?;
            }
            Operator::GlobalGet { global_index } => stack.push(globals[global_index as usize]),
            Operator::GlobalSet { global_index } => {
                globals[global_index as usize] = stack.pop().ok_or("empty stack at global.set")?;
            }
            Operator::I32Const { value } => stack.push(u64::from(value as u32)),
            Operator::I64Const { value } => stack.push(value as u64),
            Operator::I32Xor | Operator::I64Xor => {
                let a = stack.pop().ok_or("missing xor operand")?;
                let b = stack.pop().ok_or("missing xor operand")?;
                stack.push(a ^ b);
            }
            Operator::Drop => {
                stack.pop().ok_or("empty stack at drop")?;
            }
            Operator::End => {}
            other => {
                return Err(
                    format!("unexpected instruction in local-copy model: {other:?}").into(),
                );
            }
        }
    }
    match stack.as_slice() {
        [result] => Ok(*result as u32),
        _ => Err("expected one i32 return value".into()),
    }
}

pub fn program(ordinal: u32) -> Result<Case> {
    let cfg = Config {
        module_shape: Some(INTERFACE.clone()),
        allowed_instructions: InstructionKinds::new(&[InstructionKind::Variable]),
        disallow_traps: true,
        max_instructions: 12,
        max_funcs: 1,
        max_globals: 1,
        max_types: 1,
        max_memories: 0,
        max_tables: 0,
        max_tags: 0,
        max_element_segments: 0,
        max_data_segments: 0,
        allow_start_export: false,
        allow_floats: false,
        gc_enabled: false,
        exceptions_enabled: false,
        reference_types_enabled: false,
        simd_enabled: false,
        extended_const_enabled: false,
        ..Config::default()
    };
    let bytes = wasm_smith::Module::new(cfg, &mut Unstructured::new(&entropy(ordinal)))?.to_bytes();
    let args = [0, 1, (ordinal.wrapping_mul(0x9e37_79b1) | 2) as i32];
    let mut globals = Vec::new();
    let mut inputs = Vec::new();
    for payload in Parser::new(0).parse_all(&bytes) {
        match payload? {
            Payload::GlobalSection(section) => {
                for entry in section {
                    let entry = entry?;
                    let mut init = entry.init_expr.get_operators_reader();
                    globals.push(match init.read()? {
                        Operator::I32Const { value } => u64::from(value as u32),
                        Operator::I64Const { value } => value as u64,
                        _ => return Err("expected integer initializer".into()),
                    });
                }
            }
            Payload::CodeSectionEntry(body) => {
                for arg in args {
                    inputs.push((arg, Observation::Value(model(&body, &mut globals, arg)?)));
                }
            }
            _ => {}
        }
    }
    if inputs.len() != args.len() {
        return Err("expected one generated function".into());
    }
    Ok(Case {
        name: "smith_local_copies",
        bytes,
        inputs,
    })
}
