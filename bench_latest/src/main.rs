use std::{env, error::Error, fs, hint::black_box, time::Instant};

type Result<T> = std::result::Result<T, Box<dyn Error>>;

// Each worker serves one cell of the interleaved schedule. Return both values
// so the coordinator can check the warmup as well as the timed call.
fn sample<E: std::fmt::Display>(
    mut call: impl FnMut() -> std::result::Result<i32, E>,
) -> Result<()> {
    let warm = call().map_err(|e| e.to_string())? as u32;
    let start = Instant::now();
    let value = black_box(call()).map_err(|e| e.to_string())? as u32;
    let ns = start.elapsed().as_nanos();
    println!("ns={ns} res={value} warm={warm}");
    Ok(())
}

fn main() -> Result<()> {
    let args: Vec<_> = env::args().skip(1).collect();
    let [engine, path, export, arg] = args.as_slice() else {
        return Err("usage: latest-bench ENGINE MODULE EXPORT I32_ARG".into());
    };
    let bytes = fs::read(path)?;
    let arg: i32 = arg.parse()?;
    match engine.as_str() {
        "clever-interp" => {
            let mut instance = clever_runtime::Instance::new(&bytes, export)?;
            sample(|| instance.call(arg))
        }
        "wasmi" => {
            let engine = wasmi::Engine::default();
            let module = wasmi::Module::new(&engine, &bytes[..])?;
            let mut store = wasmi::Store::new(&engine, ());
            let instance =
                wasmi::Linker::new(&engine).instantiate_and_start(&mut store, &module)?;
            let f = instance.get_typed_func::<i32, i32>(&store, export)?;
            sample(|| f.call(&mut store, arg))
        }
        "wasmtime" => {
            let engine = wasmtime::Engine::default();
            let module = wasmtime::Module::new(&engine, &bytes)?;
            let mut store = wasmtime::Store::new(&engine, ());
            let instance = wasmtime::Instance::new(&mut store, &module, &[])?;
            let f = instance.get_typed_func::<i32, i32>(&mut store, export)?;
            sample(|| f.call(&mut store, arg))
        }
        _ => Err(format!("unknown engine {engine}").into()),
    }
}
