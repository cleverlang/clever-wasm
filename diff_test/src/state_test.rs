use crate::{
    Result,
    engines::{self, Runtime},
};

const JOURNAL: &str = r#"
(module
  (memory $journal (export "journal") 1 1)
  (memory $latest (export "latest") 1 1)
  (global $count (export "count") (mut i32) (i32.const 0))
  (global $total (export "total") (mut i64) (i64.const 0))
  (func (export "append") (param $amount i32) (result i64 i32)
    (local $pos i32)
    global.get $total
    global.get $count i32.const 4 i32.mul local.tee $pos
    local.get $amount i32.store $journal
    i32.const 8 local.get $pos i32.const 4 memory.copy $latest $journal
    global.get $count i32.const 1 i32.add global.set $count
    global.get $total local.get $amount i64.extend_i32_s i64.add global.set $total
    local.get $pos))
"#;

#[derive(Debug, PartialEq)]
struct State {
    returned: (i64, i32),
    count: i32,
    total: i64,
    journal_hash: u64,
    latest_hash: u64,
}

fn page_hash(memory: &[u8]) -> Result<u64> {
    if memory.len() != 65536 {
        return Err(format!("expected a 65536-byte page, got {} bytes", memory.len()).into());
    }
    Ok(memory.iter().fold(0xcbf2_9ce4_8422_2325_u64, |hash, byte| {
        (hash ^ u64::from(*byte)).wrapping_mul(0x0100_0000_01b3)
    }))
}

fn verify(engine: &str, mut append: impl FnMut(i32) -> Result<State>) -> Result<()> {
    // Golden FNV-1a values were computed independently over zero-filled pages
    // patched with the little-endian journal entries and last entry at byte 8.
    let expected = [
        (
            7,
            (0, 0),
            1,
            7,
            0x5b12_2cf9_92aa_2322,
            0xd84d_32a7_1e0d_f582,
        ),
        (
            0,
            (7, 4),
            2,
            7,
            0x5b12_2cf9_92aa_2322,
            0xeb05_052e_a5b6_2325,
        ),
        (
            -3,
            (7, 8),
            3,
            4,
            0x78f4_8c9e_f927_917c,
            0xd416_7c1a_9a3e_7103,
        ),
    ];
    for (amount, returned, count, total, journal_hash, latest_hash) in expected {
        let actual = append(amount).map_err(|e| format!("{engine} append({amount}): {e}"))?;
        assert_eq!(
            actual,
            State {
                returned,
                count,
                total,
                journal_hash,
                latest_hash
            },
            "{engine} append({amount})"
        );
    }
    Ok(())
}

#[test]
fn exported_journal_state() -> Result<()> {
    let module = wat::parse_str(JOURNAL)?;
    for (name, runtime) in engines::matrix()? {
        match runtime {
            Runtime::Clever => continue,
            Runtime::Wasmi(engine) => {
                let mut store = wasmi::Store::new(&engine, ());
                let instance = wasmi::Linker::new(&engine).instantiate_and_start(
                    &mut store,
                    &wasmi::Module::new(&engine, &module[..])?,
                )?;
                let append = instance.get_typed_func::<i32, (i64, i32)>(&store, "append")?;
                let count = instance
                    .get_global(&store, "count")
                    .ok_or("missing count")?;
                let total = instance
                    .get_global(&store, "total")
                    .ok_or("missing total")?;
                let journal = instance
                    .get_memory(&store, "journal")
                    .ok_or("missing journal")?;
                let latest = instance
                    .get_memory(&store, "latest")
                    .ok_or("missing latest")?;
                verify(name, |amount| {
                    Ok(State {
                        returned: append.call(&mut store, amount)?,
                        count: count.get(&store).i32().ok_or("expected i32 count")?,
                        total: total.get(&store).i64().ok_or("expected i64 total")?,
                        journal_hash: page_hash(journal.data(&store))?,
                        latest_hash: page_hash(latest.data(&store))?,
                    })
                })?;
            }
            Runtime::Wasmtime(engine) => {
                let mut store = wasmtime::Store::new(&engine, ());
                let instance = wasmtime::Instance::new(
                    &mut store,
                    &wasmtime::Module::new(&engine, &module)?,
                    &[],
                )?;
                let append = instance.get_typed_func::<i32, (i64, i32)>(&mut store, "append")?;
                let count = instance
                    .get_global(&mut store, "count")
                    .ok_or("missing count")?;
                let total = instance
                    .get_global(&mut store, "total")
                    .ok_or("missing total")?;
                let journal = instance
                    .get_memory(&mut store, "journal")
                    .ok_or("missing journal")?;
                let latest = instance
                    .get_memory(&mut store, "latest")
                    .ok_or("missing latest")?;
                verify(name, |amount| {
                    Ok(State {
                        returned: append.call(&mut store, amount)?,
                        count: count.get(&mut store).i32().ok_or("expected i32 count")?,
                        total: total.get(&mut store).i64().ok_or("expected i64 total")?,
                        journal_hash: page_hash(journal.data(&store))?,
                        latest_hash: page_hash(latest.data(&store))?,
                    })
                })?;
            }
        }
        eprintln!("{name} matched all three journal states");
    }
    Ok(())
}
