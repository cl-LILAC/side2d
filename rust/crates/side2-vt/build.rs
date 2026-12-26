use std::env;
use std::path::PathBuf;

fn main() {
    println!("cargo:rerun-if-env-changed=SIDE2_GHOSTTY_VT_DIR");
    println!("cargo:rerun-if-changed=c/side2_vt_shim.c");

    let target = env::var("TARGET").unwrap_or_default();
    let zig_target = if target.starts_with("aarch64-") {
        "aarch64-linux-musl"
    } else {
        "x86_64-linux-musl"
    };

    let vt_dir = env::var("SIDE2_GHOSTTY_VT_DIR")
        .map(PathBuf::from)
        .unwrap_or_else(|_| {
            let manifest_dir = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap());
            manifest_dir
                .join("../../../.tools/ghostty-vt")
                .join(zig_target)
        });

    let inc_dir = vt_dir.join("include");
    let lib_dir = vt_dir.join("lib");

    if !inc_dir.join("ghostty/vt.h").exists() || !lib_dir.join("libghostty-vt.a").exists() {
        panic!(
            "libghostty-vt.a not found under {} (run ./tools/build-ghostty-vt.sh {} first)",
            vt_dir.display(),
            zig_target
        );
    }

    // The library and its headers live outside the crate. Without these,
    // replacing them left cargo linking the objects it had already built.
    println!(
        "cargo:rerun-if-changed={}",
        lib_dir.join("libghostty-vt.a").display()
    );
    println!("cargo:rerun-if-changed={}", inc_dir.display());
    println!(
        "cargo:rerun-if-changed={}",
        vt_dir.join(".built-from").display()
    );

    cc::Build::new()
        .file("c/side2_vt_shim.c")
        .include(&inc_dir)
        .define("GHOSTTY_STATIC", None)
        .flag_if_supported("-std=c11")
        .flag_if_supported("-Wall")
        .flag_if_supported("-Wextra")
        .compile("side2_vt_shim");

    println!("cargo:rustc-link-search=native={}", lib_dir.display());
    println!("cargo:rustc-link-lib=static=ghostty-vt");
}
