mod corpus;
mod engines;
mod features;
mod smith;
#[cfg(test)]
mod state_test;

use serde::Serialize;
use serde_json::json;
use std::{
    collections::{BTreeMap, HashSet},
    env,
    error::Error,
    fs,
    io::{BufWriter, Write},
    path::Path,
    time::Instant,
};

type Result<T> = std::result::Result<T, Box<dyn Error>>;

#[derive(Debug, PartialEq, Serialize)]
enum Observation {
    Value(u32),
    DivisionByZero,
    Error(String),
}

#[derive(Default, Serialize)]
struct Counts {
    module_runs: u64,
    matching_values: u64,
    matching_traps: u64,
    wrong_results: u64,
    setup_errors: u64,
}

#[derive(Serialize)]
struct Summary {
    modules: u32,
    distinct_modules: usize,
    duplicate_candidates: u64,
    families: BTreeMap<&'static str, u32>,
    engines: BTreeMap<&'static str, Counts>,
    feature_examples: BTreeMap<&'static str, BTreeMap<&'static str, String>>,
    elapsed_seconds: f64,
}

fn write_difference(
    file: &mut Option<BufWriter<fs::File>>,
    record: serde_json::Value,
) -> Result<()> {
    let writer = match file {
        Some(writer) => writer,
        None => {
            let dir = Path::new(env!("CARGO_MANIFEST_DIR")).join("../out/diff-mismatches");
            fs::create_dir_all(&dir)?;
            let stamp = std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)?
                .as_nanos();
            let path = dir.join(format!("observations-{stamp}-{}.jsonl", std::process::id()));
            eprintln!("Writing discrepancies to {}", path.display());
            file.insert(BufWriter::new(fs::File::create_new(path)?))
        }
    };
    serde_json::to_writer(&mut *writer, &record)?;
    writeln!(writer)?;
    Ok(())
}

fn main() -> Result<()> {
    let args: Vec<_> = env::args().skip(1).collect();
    let count = match &args[..] {
        [] => 10240,
        [flag, n] if flag == "--modules" => n.parse::<u32>()?,
        _ => return Err("usage: diff-conformance [--modules COUNT]".into()),
    };
    if count == 0 {
        return Err("module count must be positive".into());
    }
    let start = Instant::now();
    let engines = engines::matrix()?;
    let mut discrepancies = None;
    let mut distinct = HashSet::new();
    let mut next_ordinal = [0u32; corpus::FAMILY_COUNT];
    let mut summary = Summary {
        modules: count,
        distinct_modules: 0,
        duplicate_candidates: 0,
        families: BTreeMap::new(),
        engines: BTreeMap::new(),
        feature_examples: BTreeMap::new(),
        elapsed_seconds: 0.0,
    };

    for id in 0..count {
        let family = id as usize % corpus::FAMILY_COUNT;
        let case = loop {
            let ordinal = next_ordinal[family];
            next_ordinal[family] = ordinal.checked_add(1).ok_or("corpus ordinals exhausted")?;
            let candidate = corpus::generate(family, ordinal)?;
            if distinct.insert(candidate.bytes.clone()) {
                break candidate;
            }
            summary.duplicate_candidates += 1;
        };
        *summary.families.entry(case.name).or_default() += 1;
        for (name, runtime) in &engines {
            let counts = summary.engines.entry(name).or_default();
            counts.module_runs += 1;
            let mut log = |detail| {
                write_difference(
                    &mut discrepancies,
                    json!({
                        "module": id, "family": case.name, "engine": name, "observation": detail
                    }),
                )
            };
            match runtime.run(&case) {
                Ok(actual) => {
                    assert_eq!(actual.len(), case.inputs.len());
                    for ((arg, expected), observed) in case.inputs.iter().zip(actual) {
                        if observed != *expected {
                            counts.wrong_results += 1;
                            log(json!({"arg": arg, "expected": expected, "actual": observed}))?;
                        } else if matches!(observed, Observation::DivisionByZero) {
                            counts.matching_traps += 1;
                        } else {
                            counts.matching_values += 1;
                        }
                    }
                }
                Err(e) => {
                    counts.setup_errors += 1;
                    log(
                        json!({"expected": "instantiate and resolve run", "actual": e.to_string()}),
                    )?;
                }
            }
        }
    }
    let mut feature_errors = 0;
    for case in features::examples()? {
        let row = summary.feature_examples.entry(case.name).or_default();
        for (name, runtime) in &engines {
            let status = match runtime.run(&case) {
                Ok(actual) if actual.as_slice() == std::slice::from_ref(&case.inputs[0].1) => {
                    "pass".to_string()
                }
                Ok(other) => {
                    feature_errors += 1;
                    format!("expected {:?}, got {other:?}", case.inputs[0].1)
                }
                Err(error)
                    if matches!(runtime, engines::Runtime::Clever)
                        && features::known_clever_limit(case.name, error.as_ref()) =>
                {
                    format!("unsupported: {error}")
                }
                Err(error) => {
                    feature_errors += 1;
                    format!("setup: {error}")
                }
            };
            if status != "pass" {
                let (arg, expected) = &case.inputs[0];
                write_difference(
                    &mut discrepancies,
                    json!({
                        "feature": case.name, "engine": name, "arg": arg, "expected": expected, "actual": status
                    }),
                )?;
            }
            row.insert(name, status);
        }
    }
    if let Some(mut file) = discrepancies {
        file.flush()?;
    }
    summary.distinct_modules = distinct.len();
    summary.elapsed_seconds = start.elapsed().as_secs_f64();
    println!("{}", serde_json::to_string_pretty(&summary)?);
    if summary.distinct_modules != count as usize {
        return Err("duplicate modules".into());
    }
    if summary
        .engines
        .values()
        .any(|c| c.wrong_results + c.setup_errors != 0)
        || feature_errors > 0
    {
        return Err("conformance observations differed".into());
    }
    Ok(())
}
