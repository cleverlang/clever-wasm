// Rust standard library guest for tests/conformance/test_wasi_p2.py (target wasm32-wasip2).
use std::collections::HashMap;
use std::fs;
use std::io::{self, BufRead, Read, Seek, SeekFrom, Write};
use std::time::{Duration, Instant, SystemTime};

fn show<T: std::fmt::Debug>(n: &str, r: io::Result<T>) {
    match r {
        Ok(v) => println!("{n}: ok {v:?}"),
        Err(e) => println!("{n}: err {:?}", e.kind()),
    }
}

fn main() {
    let mut v: Vec<_> = std::env::vars().collect();
    v.sort();
    println!("env {v:?} args {:?}", std::env::args().skip(1).collect::<Vec<_>>());
    let mut s = String::new();
    io::stdin().lock().read_line(&mut s).unwrap();
    let mut rest = Vec::new();
    io::stdin().read_to_end(&mut rest).unwrap();
    println!("line {s:?} rest {}", rest.len());
    show("write", fs::write("/d/a.txt", b"hello world"));
    fs::OpenOptions::new().append(true).open("/d/a.txt").unwrap().write_all(b"+app").unwrap();
    let mut f = fs::OpenOptions::new().read(true).write(true).open("/d/a.txt").unwrap();
    f.seek(SeekFrom::Start(6)).unwrap();
    f.write_all(b"WORLD").unwrap();
    f.seek(SeekFrom::Start(0)).unwrap();
    let mut t = String::new();
    f.read_to_string(&mut t).unwrap();
    println!("{t}");
    show("set_len", f.set_len(5));
    drop(f);
    show("mkdir", fs::create_dir("/d/sub"));
    show("mkdir again", fs::create_dir("/d/sub"));
    show("rename", fs::rename("/d/a.txt", "/d/sub/b.txt"));
    show("link", fs::hard_link("/d/sub/b.txt", "/d/c.txt"));
    let mut n: Vec<_> = fs::read_dir("/d").unwrap().map(|e| e.unwrap().file_name().into_string().unwrap()).collect();
    n.sort();
    println!("{n:?}");
    show("rmdir full", fs::remove_dir("/d/sub"));
    show("copy", fs::copy("/d/c.txt", "/d/copy.txt"));
    for p in ["/d/../secret.txt", "/d/escape_link/secret.txt", "/d/abs_link/passwd", "/d/escape_file", "/d/sub/../../secret.txt"] {
        show(p, fs::read_to_string(p));
    }
    show("write outside", fs::write("/d/../new", "x"));
    let t0 = Instant::now();
    std::thread::sleep(Duration::from_millis(20));
    println!("slept {}", t0.elapsed() >= Duration::from_millis(20));
    println!("wall {}", SystemTime::now().duration_since(SystemTime::UNIX_EPOCH).unwrap().as_secs() > 1_700_000_000);
    let m: HashMap<u32, u32> = (0..100).map(|i| (i, i * i)).collect();
    println!("map {}", m.values().sum::<u32>());
    println!("{}", "x".repeat(300_000));
    eprintln!("to stderr");
    std::process::exit(7);
}
