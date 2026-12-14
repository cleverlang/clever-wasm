fn main() {
    let source = "../../dist/clever_wasm.c";
    println!("cargo:rerun-if-changed={source}");
    println!("cargo:rerun-if-changed=../../dist/clever_wasm.h");
    cc::Build::new()
        .file(source)
        .std("c11")
        .opt_level(3)
        .warnings(false)
        .compile("clever_wasm");
}
