use std::env;
use std::fs;
use std::time::Instant;

fn run_wasmi_exec(wasm_bytes: &[u8], export_name: &str, raw_args: &[u64]) -> Result<u64, String> {
    let engine = wasmi::Engine::default();
    let module = wasmi::Module::new(&engine, wasm_bytes).map_err(|e| format!("compile: {e}"))?;
    let mut store = wasmi::Store::new(&engine, ());
    let linker = wasmi::Linker::<()>::new(&engine);
    let inst = linker
        .instantiate(&mut store, &module)
        .map_err(|e| format!("inst: {e}"))?
        .start(&mut store)
        .map_err(|e| format!("start: {e}"))?;
    let func = inst
        .get_func(&store, export_name)
        .ok_or_else(|| format!("missing export {export_name}"))?;
    let ty = func.ty(&store);
    let mut vals = Vec::new();
    for (i, p) in ty.params().iter().enumerate() {
        let a = *raw_args.get(i).unwrap_or(&0);
        match p {
            wasmi::core::ValType::I32 => vals.push(wasmi::Val::I32(a as u32 as i32)),
            wasmi::core::ValType::I64 => vals.push(wasmi::Val::I64(a as i64)),
            _ => return Err("unsupported param type".into()),
        }
    }
    let mut results = vec![wasmi::Val::I32(0); ty.results().len()];
    func.call(&mut store, &vals, &mut results)
        .map_err(|e| format!("trap: {e}"))?;
    if results.is_empty() {
        return Ok(0);
    }
    match results[0] {
        wasmi::Val::I32(v) => Ok((v as u32) as u64),
        wasmi::Val::I64(v) => Ok(v as u64),
        _ => Err("unsupported result type".into()),
    }
}

fn bench_validate(wasm_bytes: &[u8], iters: u64) {
    // 1. wasmi parse + validate (Engine + Module::new)
    let mut wasmi_ns = Vec::with_capacity(iters as usize);
    let engine = wasmi::Engine::default();
    // warmup
    let _ = wasmi::Module::new(&engine, wasm_bytes).unwrap();
    for _ in 0..iters {
        let t0 = Instant::now();
        let m = wasmi::Module::new(&engine, wasm_bytes).unwrap();
        std::hint::black_box(&m);
        wasmi_ns.push(t0.elapsed().as_nanos() as u64);
    }
    wasmi_ns.sort();
    let wasmi_med = wasmi_ns[wasmi_ns.len() / 2];

    // 2. wasmtime validate-only (Module::validate)
    let wt_engine = wasmtime::Engine::default();
    let mut wt_val_ns = Vec::with_capacity(iters as usize);
    wasmtime::Module::validate(&wt_engine, wasm_bytes).unwrap();
    for _ in 0..iters {
        let t0 = Instant::now();
        wasmtime::Module::validate(&wt_engine, wasm_bytes).unwrap();
        wt_val_ns.push(t0.elapsed().as_nanos() as u64);
    }
    wt_val_ns.sort();
    let wt_val_med = wt_val_ns[wt_val_ns.len() / 2];

    println!("wasmi_parse_ns={} wasmtime_validate_ns={}", wasmi_med, wt_val_med);
}

fn bench_exec(wasm_bytes: &[u8], export_name: &str, raw_args: &[u64], iters: u64) {
    // 1. wasmi (interpreter, compiled once, executed `iters` times)
    let engine = wasmi::Engine::default();
    let module = wasmi::Module::new(&engine, wasm_bytes).unwrap();
    let mut store = wasmi::Store::new(&engine, ());
    let linker = wasmi::Linker::<()>::new(&engine);
    let inst = linker.instantiate(&mut store, &module).unwrap().start(&mut store).unwrap();
    let func = inst.get_func(&store, export_name).unwrap();
    let ty = func.ty(&store);
    let mut vals = Vec::new();
    for (i, p) in ty.params().iter().enumerate() {
        let a = *raw_args.get(i).unwrap_or(&0);
        match p {
            wasmi::core::ValType::I32 => vals.push(wasmi::Val::I32(a as u32 as i32)),
            wasmi::core::ValType::I64 => vals.push(wasmi::Val::I64(a as i64)),
            _ => panic!("unsupported param"),
        }
    }
    let mut results = vec![wasmi::Val::I32(0); ty.results().len()];
    // warmup
    func.call(&mut store, &vals, &mut results).unwrap();
    let mut wasmi_ns = Vec::with_capacity(iters as usize);
    for _ in 0..iters {
        let t0 = Instant::now();
        func.call(&mut store, &vals, &mut results).unwrap();
        std::hint::black_box(&results);
        wasmi_ns.push(t0.elapsed().as_nanos() as u64);
    }
    wasmi_ns.sort();
    let wasmi_res: u64 = match results[0] {
        wasmi::Val::I32(v) => (v as u32) as u64,
        wasmi::Val::I64(v) => v as u64,
        _ => 0,
    };

    // 2. wasmtime (Cranelift JIT, compiled once, executed `iters` times)
    let wt_engine = wasmtime::Engine::default();
    let wt_mod = wasmtime::Module::new(&wt_engine, wasm_bytes).unwrap();
    let mut wt_store = wasmtime::Store::new(&wt_engine, ());
    let wt_inst = wasmtime::Instance::new(&mut wt_store, &wt_mod, &[]).unwrap();
    let wt_func = wt_inst.get_func(&mut wt_store, export_name).unwrap();
    let wt_ty = wt_func.ty(&wt_store);
    let mut wt_vals = Vec::new();
    for (i, p) in wt_ty.params().enumerate() {
        let a = *raw_args.get(i).unwrap_or(&0);
        match p {
            wasmtime::ValType::I32 => wt_vals.push(wasmtime::Val::I32(a as u32 as i32)),
            wasmtime::ValType::I64 => wt_vals.push(wasmtime::Val::I64(a as i64)),
            _ => panic!("unsupported param"),
        }
    }
    let mut wt_res = vec![wasmtime::Val::I32(0); wt_ty.results().len()];
    wt_func.call(&mut wt_store, &wt_vals, &mut wt_res).unwrap();
    let mut wt_ns = Vec::with_capacity(iters as usize);
    for _ in 0..iters {
        let t0 = Instant::now();
        wt_func.call(&mut wt_store, &wt_vals, &mut wt_res).unwrap();
        std::hint::black_box(&wt_res);
        wt_ns.push(t0.elapsed().as_nanos() as u64);
    }
    wt_ns.sort();
    let wt_out: u64 = match wt_res[0] {
        wasmtime::Val::I32(v) => (v as u32) as u64,
        wasmtime::Val::I64(v) => v as u64,
        _ => 0,
    };
    assert_eq!(wasmi_res, wt_out, "wasmi vs wasmtime mismatch");

    println!(
        "wasmi_ns={} wasmtime_ns={} res={}",
        wasmi_ns[wasmi_ns.len() / 2],
        wt_ns[wt_ns.len() / 2],
        wasmi_res
    );
}

fn main() {
    let args: Vec<String> = env::args().collect();
    if args.len() < 3 {
        eprintln!("Usage: {} exec|bench-val|bench-exec|dump-cwasm <file.wasm> ...", args[0]);
        std::process::exit(2);
    }
    let bytes = fs::read(&args[2]).expect("read wasm");
    match args[1].as_str() {
        "exec" => {
            let exp = &args[3];
            let call_args: Vec<u64> = args[4..].iter().map(|s| s.parse().unwrap()).collect();
            match run_wasmi_exec(&bytes, exp, &call_args) {
                Ok(v) => println!("trap=0 res={}", v),
                Err(_) => println!("trap=1 res=0"),
            }
        }
        "bench-val" => {
            let iters: u64 = args[3].parse().unwrap();
            bench_validate(&bytes, iters);
        }
        "bench-exec" => {
            let exp = &args[3];
            let iters: u64 = args[4].parse().unwrap();
            let call_args: Vec<u64> = args[5..].iter().map(|s| s.parse().unwrap()).collect();
            bench_exec(&bytes, exp, &call_args, iters);
        }
        "dump-cwasm" => {
            // The code wasmtime runs for this module (the default Config, as in bench-exec), as
            // an ELF image: inspect it with `llvm-objdump -d <out>`.
            let engine = wasmtime::Engine::default();
            let img = engine.precompile_module(&bytes).expect("compile");
            fs::write(&args[3], img).expect("write");
        }
        _ => std::process::exit(2),
    }
}
