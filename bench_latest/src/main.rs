use std::{env, error::Error, fs, hint::black_box, time::{Duration, Instant}};

type Result<T> = std::result::Result<T, Box<dyn Error>>;

// Warm up for at least 3 calls and `warmup_ms` ms, then record `iters` calls and report median ns.
fn sample<E: std::fmt::Display>(
    iters: usize,
    warmup_ms: u64,
    mut call: impl FnMut() -> std::result::Result<i32, E>,
) -> Result<()> {
    let warm_dur = Duration::from_millis(warmup_ms);
    let w0 = Instant::now();
    let mut warm = 0u32;
    let mut w = 0usize;
    while w < 3 || w0.elapsed() < warm_dur {
        warm = black_box(call()).map_err(|e| e.to_string())? as u32;
        w += 1;
    }
    let mut times = Vec::with_capacity(iters);
    let mut value = 0u32;
    for _ in 0..iters {
        let start = Instant::now();
        value = black_box(call()).map_err(|e| e.to_string())? as u32;
        times.push(start.elapsed().as_nanos() as u64);
    }
    times.sort_unstable();
    let ns = times[times.len() / 2];
    println!("ns={ns} res={value} warm={warm}");
    Ok(())
}

fn run_wasmtime(
    bytes: &[u8],
    export: &str,
    arg: i32,
    iters: usize,
    warmup_ms: u64,
    config: wasmtime::Config,
    use_fuel: bool,
) -> Result<()> {
    let engine = wasmtime::Engine::new(&config)?;
    let module = wasmtime::Module::new(&engine, bytes)?;
    let mut store = wasmtime::Store::new(&engine, ());
    if use_fuel {
        store.set_fuel(u64::MAX / 2)?;
    }
    let instance = wasmtime::Instance::new(&mut store, &module, &[])?;
    let f = instance.get_typed_func::<i32, i32>(&mut store, export)?;
    sample(iters, warmup_ms, || {
        if use_fuel {
            store.set_fuel(u64::MAX / 2)?;
        }
        f.call(&mut store, arg)
    })
}

fn main() -> Result<()> {
    let args: Vec<_> = env::args().skip(1).collect();
    if args.len() < 4 || args.len() > 6 {
        return Err("usage: latest-bench ENGINE MODULE EXPORT I32_ARG [ITERS] [WARMUP_MS]".into());
    }
    let engine = &args[0];
    let path = &args[1];
    let export = &args[2];
    let arg: i32 = args[3].parse()?;
    let iters: usize = args.get(4).map(|s| s.parse()).transpose()?.unwrap_or(21).max(1);
    let warmup_ms: u64 = args.get(5).map(|s| s.parse()).transpose()?.unwrap_or(50);
    let bytes = fs::read(path)?;

    match engine.as_str() {
        "clever-interp" => {
            let mut instance = clever_runtime::Instance::new(&bytes, export)?;
            let it = iters.min(5);
            sample(it, 0, || instance.call(arg))
        }
        "wasmi" => {
            let eng = wasmi::Engine::default();
            let module = wasmi::Module::new(&eng, &bytes[..])?;
            let mut store = wasmi::Store::new(&eng, ());
            let instance =
                wasmi::Linker::new(&eng).instantiate_and_start(&mut store, &module)?;
            let f = instance.get_typed_func::<i32, i32>(&mut store, export)?;
            sample(iters.min(11), warmup_ms.min(20), || f.call(&mut store, arg))
        }
        "wasmtime" | "wasmtime-speed" => {
            let mut cfg = wasmtime::Config::new();
            cfg.cranelift_opt_level(wasmtime::OptLevel::Speed);
            run_wasmtime(&bytes, export, arg, iters, warmup_ms, cfg, false)
        }
        "wasmtime-speed-size" => {
            let mut cfg = wasmtime::Config::new();
            cfg.cranelift_opt_level(wasmtime::OptLevel::SpeedAndSize);
            run_wasmtime(&bytes, export, arg, iters, warmup_ms, cfg, false)
        }
        "wasmtime-none" => {
            let mut cfg = wasmtime::Config::new();
            cfg.cranelift_opt_level(wasmtime::OptLevel::None);
            run_wasmtime(&bytes, export, arg, iters, warmup_ms, cfg, false)
        }
        "wasmtime-no-guard" => {
            let mut cfg = wasmtime::Config::new();
            cfg.cranelift_opt_level(wasmtime::OptLevel::Speed);
            cfg.memory_guard_size(0);
            cfg.memory_reservation(0);
            cfg.memory_reservation_for_growth(0);
            run_wasmtime(&bytes, export, arg, iters, warmup_ms, cfg, false)
        }
        "wasmtime-fuel" => {
            let mut cfg = wasmtime::Config::new();
            cfg.cranelift_opt_level(wasmtime::OptLevel::Speed);
            cfg.consume_fuel(true);
            run_wasmtime(&bytes, export, arg, iters, warmup_ms, cfg, true)
        }
        "wasmtime-pulley" => {
            let mut cfg = wasmtime::Config::new();
            cfg.target("pulley64")?;
            run_wasmtime(&bytes, export, arg, iters.min(11), warmup_ms.min(20), cfg, false)
        }
        _ => Err(format!("unknown engine {engine}").into()),
    }
}
