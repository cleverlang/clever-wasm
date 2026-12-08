use crate::{Observation, Result, corpus::Case};
use wasmtime::{Config, OptLevel};

pub enum Runtime {
    Clever,
    Wasmi(wasmi::Engine),
    Wasmtime(wasmtime::Engine),
}

pub fn matrix() -> Result<Vec<(&'static str, Runtime)>> {
    let mut engines = vec![
        ("clever-interp", Runtime::Clever),
        ("wasmi", Runtime::Wasmi(wasmi::Engine::default())),
    ];
    for name in [
        "default",
        "portable_checks",
        "speed_and_size",
        "opt_none",
        "nan_canon_mem64",
        "pulley",
    ] {
        let mut cfg = Config::new();
        cfg.strategy(wasmtime::Strategy::Cranelift)
            .cranelift_opt_level(OptLevel::Speed);
        match name {
            "portable_checks" => {
                cfg.signals_based_traps(false)
                    .memory_guard_size(0)
                    .memory_reservation(0);
            }
            "speed_and_size" => {
                cfg.cranelift_opt_level(OptLevel::SpeedAndSize)
                    .signals_based_traps(false);
            }
            "opt_none" => {
                cfg.cranelift_opt_level(OptLevel::None);
            }
            "nan_canon_mem64" => {
                cfg.cranelift_nan_canonicalization(true).wasm_memory64(true);
            }
            "pulley" => {
                cfg.target(if cfg!(target_pointer_width = "64") {
                    "pulley64"
                } else {
                    "pulley32"
                })?;
            }
            _ => {}
        }
        let engine =
            wasmtime::Engine::new(&cfg).map_err(|e| format!("{name} engine setup: {e:#}"))?;
        engines.push((name, Runtime::Wasmtime(engine)));
    }
    Ok(engines)
}

impl Runtime {
    pub fn run(&self, case: &Case) -> Result<Vec<Observation>> {
        let mut observations = Vec::with_capacity(case.inputs.len());
        match self {
            Self::Clever => {
                let mut instance = clever_runtime::Instance::new(&case.bytes, "run")?;
                for &(arg, _) in &case.inputs {
                    observations.push(match instance.call(arg) {
                        Ok(v) => Observation::Value(v as u32),
                        Err(clever_runtime::Status("call", 2)) => Observation::DivisionByZero,
                        Err(other) => Observation::Error(other.to_string()),
                    });
                }
            }
            Self::Wasmi(engine) => {
                let module = wasmi::Module::new(engine, &case.bytes[..])?;
                let mut store = wasmi::Store::new(engine, ());
                let instance =
                    wasmi::Linker::new(engine).instantiate_and_start(&mut store, &module)?;
                let f = instance.get_typed_func::<i32, i32>(&store, "run")?;
                for &(arg, _) in &case.inputs {
                    observations.push(match f.call(&mut store, arg) {
                        Ok(v) => Observation::Value(v as u32),
                        Err(e)
                            if e.as_trap_code() == Some(wasmi::TrapCode::IntegerDivisionByZero) =>
                        {
                            Observation::DivisionByZero
                        }
                        Err(e) => Observation::Error(e.to_string()),
                    });
                }
            }
            Self::Wasmtime(engine) => {
                let module = wasmtime::Module::new(engine, &case.bytes)?;
                let mut store = wasmtime::Store::new(engine, ());
                let instance = wasmtime::Instance::new(&mut store, &module, &[])?;
                let f = instance.get_typed_func::<i32, i32>(&mut store, "run")?;
                for &(arg, _) in &case.inputs {
                    observations.push(match f.call(&mut store, arg) {
                        Ok(v) => Observation::Value(v as u32),
                        Err(e)
                            if e.downcast_ref::<wasmtime::Trap>()
                                == Some(&wasmtime::Trap::IntegerDivisionByZero) =>
                        {
                            Observation::DivisionByZero
                        }
                        Err(e) => Observation::Error(format!("{e:#}")),
                    });
                }
            }
        }
        Ok(observations)
    }
}
