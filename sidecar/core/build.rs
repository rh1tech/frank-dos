//! Builds host/ (the DOS machine as a static library) with CMake. Needs a C
//! and C++ compiler, CMake, nasm and Python 3 (the BIOS ROM, the diskette).
use std::path::PathBuf;

fn main() {
    let top = PathBuf::from(std::env::var("CARGO_MANIFEST_DIR").unwrap()).join("../..").canonicalize().unwrap();
    for d in ["host", "src", "floppy", "tools/mkrom.py", "tools/mkfloppy.py"] {
        println!("cargo:rerun-if-changed={}", top.join(d).display());
    }
    let dst = cmake::Config::new(top.join("host"))
        .define("ENGINE_ONLY", "ON")
        .profile("RelWithDebInfo") // (the runner's: -O2, and what is checked on the bench)
        .build();
    println!("cargo:rustc-link-search=native={}/lib", dst.display());
    println!("cargo:rustc-link-lib=static=frankengine");
    let os = std::env::var("CARGO_CFG_TARGET_OS").unwrap();
    if os == "macos" {
        println!("cargo:rustc-link-lib=c++");
        return;
    }
    // the C++ library goes into the program, so that it needs none installed
    let mut statics = vec!["stdc++"];
    if os == "windows" {
        statics.push("winpthread");
    }
    let cxx = cc::Build::new().cpp(true).get_compiler();
    for l in statics {
        let out = cxx.to_command().arg(format!("-print-file-name=lib{l}.a")).output().expect("the C++ compiler");
        let file = PathBuf::from(String::from_utf8_lossy(&out.stdout).trim());
        println!("cargo:rustc-link-search=native={}", file.parent().unwrap().display());
        println!("cargo:rustc-link-lib=static={l}");
    }
}
