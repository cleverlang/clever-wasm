//! Small, terminating programs with an independent Rust specification.
use crate::{Observation, Result};
use arbitrary::Unstructured;
use wasm_encoder::{
    BlockType, CodeSection, ExportKind, ExportSection, Function, FunctionSection,
    Instruction as Op, MemArg, MemorySection, MemoryType, Module, RawSection, TypeSection,
    ValType::I32,
};
use wasmparser::{Operator, Parser, Payload};

#[derive(Clone, Copy)]
pub enum Property {
    Rotate,
    Division,
    Memory,
    Dispatch,
    Select,
    Pair,
    Widen,
    SmithGlobal,
}

const PROPERTIES: [Property; 8] = [
    Property::Rotate,
    Property::Division,
    Property::Memory,
    Property::Dispatch,
    Property::Select,
    Property::Pair,
    Property::Widen,
    Property::SmithGlobal,
];

pub struct Case {
    pub name: &'static str,
    pub bytes: Vec<u8>,
    pub inputs: Vec<(i32, Observation)>,
}

pub const FAMILY_COUNT: usize = PROPERTIES.len() + 1;

pub fn generate(family: usize, ordinal: u32) -> Result<Case> {
    match PROPERTIES.get(family) {
        Some(property) => property.case(ordinal),
        None => crate::smith::program(ordinal),
    }
}

fn integer_global(seed: u32) -> Result<(Vec<u8>, i32, bool)> {
    // Ask Smith for data only. The runner adds a typed accessor and computes
    // the expected value directly from the global initializer.
    let config = wasm_smith::Config {
        min_globals: 1,
        max_globals: 1,
        max_exports: 0,
        max_imports: 0,
        max_funcs: 0,
        max_types: 0,
        max_memories: 0,
        max_tables: 0,
        max_tags: 0,
        max_element_segments: 0,
        max_data_segments: 0,
        allow_floats: false,
        reference_types_enabled: false,
        simd_enabled: false,
        exceptions_enabled: false,
        extended_const_enabled: false,
        ..Default::default()
    };
    let entropy = crate::smith::entropy(seed);
    let generated = wasm_smith::Module::new(config, &mut Unstructured::new(&entropy))?.to_bytes();
    for payload in Parser::new(0).parse_all(&generated) {
        if let Payload::GlobalSection(section) = payload? {
            let range = section.range();
            let global = section
                .into_iter()
                .next()
                .ok_or("Smith omitted the global")??;
            let mut init = global.init_expr.get_operators_reader();
            let (value, wide) = match init.read()? {
                Operator::I32Const { value } => (value, false),
                Operator::I64Const { value } => (value as i32, true),
                _ => return Err("expected an integer constant initializer".into()),
            };
            if !matches!(init.read()?, Operator::End) || !init.eof() {
                return Err("expected exactly one initializer instruction".into());
            }
            let start = usize::try_from(range.start)?;
            let end = usize::try_from(range.end)?;
            return Ok((generated[start..end].to_vec(), value, wide));
        }
    }
    Err("Smith emitted no global section".into())
}

fn emit(f: &mut Function, ops: &[Op<'_>]) {
    for op in ops {
        f.instruction(op);
    }
}

impl Property {
    pub fn case(self, ordinal: u32) -> Result<Case> {
        use Op::*;
        let key = ordinal.wrapping_mul(0x9e37_79b1);
        let mut types = TypeSection::new();
        types.ty().function([I32], [I32]);
        let mut memories = MemorySection::new();
        let mut globals = Vec::new();
        let mut global_value = 0;
        let mut f = Function::new([(1, I32)]);
        let constant = I32Const(key as i32);
        let arg = LocalGet(0);

        let name = match self {
            Self::Rotate => {
                emit(
                    &mut f,
                    &[arg, constant, I32Add, I32Const((key % 41) as i32), I32Rotl],
                );
                "rotate"
            }
            Self::Division => {
                emit(&mut f, &[constant, arg, I32DivU]);
                "unsigned_division"
            }
            Self::Memory => {
                memories.memory(MemoryType {
                    minimum: 1,
                    maximum: Some(1),
                    memory64: false,
                    shared: false,
                    page_size_log2: None,
                });
                let offset = (key % 96) as u64;
                let lane = (key / 96) % 4;
                let mem = MemArg {
                    offset,
                    align: 0,
                    target: wasm_encoder::MemArgTarget::Memory(0),
                    ordering: None,
                };
                emit(
                    &mut f,
                    &[
                        arg,
                        I32Const(15),
                        I32And,
                        I32Const((key % 7) as i32),
                        I32Shl,
                        LocalTee(1),
                        LocalGet(0),
                        constant,
                        I32Xor,
                        I32Store(mem),
                        LocalGet(1),
                        I32Load8U(MemArg {
                            offset: offset + u64::from(lane),
                            ..mem
                        }),
                    ],
                );
                "little_endian_memory"
            }
            Self::Dispatch => {
                // Two labels and a default. Exiting a block selects the next return.
                emit(
                    &mut f,
                    &[
                        Block(BlockType::Empty),
                        Block(BlockType::Empty),
                        Block(BlockType::Empty),
                        arg,
                        I32Const(3),
                        I32And,
                        BrTable(vec![0, 1].into(), 2),
                        End,
                        constant.clone(),
                        Return,
                        End,
                        constant.clone(),
                        I32Const(11),
                        I32Add,
                        Return,
                        End,
                        constant,
                        I32Const(23),
                        I32Add,
                    ],
                );
                "br_table"
            }
            Self::Select => {
                emit(
                    &mut f,
                    &[
                        arg,
                        constant.clone(),
                        I32Add,
                        LocalSet(1),
                        LocalGet(1),
                        LocalGet(0),
                        constant,
                        I32Sub,
                        LocalGet(0),
                        I32Const(1),
                        I32And,
                        Select,
                    ],
                );
                "local_select"
            }
            Self::Pair => {
                types.ty().function([], [I32, I32]);
                emit(
                    &mut f,
                    &[
                        Block(BlockType::FunctionType(1)),
                        arg,
                        constant,
                        End,
                        I32Sub,
                    ],
                );
                "multi_value_block"
            }
            Self::Widen => {
                emit(
                    &mut f,
                    &[
                        arg,
                        I32Extend8S,
                        I64ExtendI32S,
                        I64Const(i64::from(key)),
                        I64Mul,
                        I32WrapI64,
                    ],
                );
                "signed_widen"
            }
            Self::SmithGlobal => {
                let (section, value, wide) = integer_global(ordinal)?;
                globals = section;
                global_value = value;
                f.instruction(&GlobalGet(0));
                if wide {
                    f.instruction(&I32WrapI64);
                }
                emit(&mut f, &[constant, I32Add, arg, I32Xor]);
                "smith_integer_global"
            }
        };
        f.instruction(&End);
        let mut m = Module::new();
        m.section(&types);
        m.section(FunctionSection::new().function(0));
        if !memories.is_empty() {
            m.section(&memories);
        }
        if !globals.is_empty() {
            m.section(&RawSection {
                id: 6,
                data: &globals,
            });
        }
        m.section(ExportSection::new().export("run", ExportKind::Func, 0));
        m.section(CodeSection::new().function(&f));

        // The three inputs visit both br_table labels and its default, as
        // well as the specified zero-divisor trap on every division module.
        let inputs = [0, 1, key | 2]
            .map(|x| {
                let value = match self {
                    Self::Rotate => x.wrapping_add(key).rotate_left(key % 41),
                    Self::Division if x == 0 => return (0, Observation::DivisionByZero),
                    Self::Division => key / x,
                    Self::Memory => ((x ^ key) >> (8 * ((key / 96) % 4))) & 255,
                    Self::Dispatch => key.wrapping_add(match x & 3 {
                        0 => 0,
                        1 => 11,
                        _ => 23,
                    }),
                    Self::Select if x & 1 == 1 => x.wrapping_add(key),
                    Self::Select | Self::Pair => x.wrapping_sub(key),
                    Self::Widen => (x as i8 as i32 as u32).wrapping_mul(key),
                    Self::SmithGlobal => (global_value as u32).wrapping_add(key) ^ x,
                };
                (x as i32, Observation::Value(value))
            })
            .into_iter()
            .collect();
        Ok(Case {
            name,
            bytes: m.finish(),
            inputs,
        })
    }
}
