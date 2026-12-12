//! Links the archive `cargo xtask gpu nvk` builds.
use std::{env, path::PathBuf};

#[allow(dead_code)]
#[path = "../../xtask/src/gpu/radv_archive.rs"]
mod radv_archive;
#[allow(dead_code)] // The shared modules also contain xtask-only build functions.
#[path = "../../xtask/src/gpu/radv_identity.rs"]
mod radv_identity;

fn main() {
    let manifest = PathBuf::from(env::var_os("CARGO_MANIFEST_DIR").expect("set by Cargo"));
    let directory = manifest.join("../../target/gpu/nvk");
    let list = directory.join("vulkan-drivers");
    println!("cargo:rerun-if-changed={}", list.display());
    let listed = std::fs::read_to_string(&list).unwrap_or_default();
    let contains_radv = listed.lines().any(|driver| driver == "amd")
        || radv_archive::contains_radv(&directory)
            .unwrap_or_else(|error| panic!("reading native Vulkan archive index: {error:#}"));
    if contains_radv {
        radv_archive::watch_cargo(&manifest.join("../.."), &directory);
        radv_archive::verify_cargo(&manifest.join("../.."), &directory, &listed, &env::var("TARGET").expect("set by Cargo"))
            .unwrap_or_else(|error| panic!("native RADV admission failed: {error:#}. Rebuild with `cargo xtask boot build --experimental-amd`"));
    }
    println!("cargo:rustc-link-search=native={}", directory.display());
    // Mesa links its Vulkan runtime and drivers whole: their entry points
    // meet in tables by weak reference, which pulls no member from an archive.
    for (name, kind) in [
        ("stela-vulkan", "static:+whole-archive"),
        ("stela-nvk", "static"),
        ("stela-llvm", "static"),
    ] {
        let archive = directory.join(format!("lib{name}.a"));
        assert!(
            archive.is_file(),
            "{} is missing: run `cargo xtask gpu nvk`",
            archive.display()
        );
        println!("cargo:rerun-if-changed={}", archive.display());
        println!("cargo:rustc-link-lib={kind}={name}");
    }
    // What turns NIR into machine code: the C archives (NVK, NIR and the
    // Vulkan runtime) and the Rust NAK and NIL build from, with the
    // toolchain. NVK's own pipeline cache UUID is the same for every build
    // (`compat/mesa/build_id.c`), so this keys the pipeline store instead.
    stela_fingerprint::emit(
        "STELA_MESA_COMPILER_SHA256",
        &[
            ".",
            "../../target/gpu/nvk/libstela-nvk.a",
            "../../target/gpu/nvk/libstela-vulkan.a",
            "../../target/gpu/nvk/build/src/compiler/rust/libcompiler.rlib.p",
            "../../target/gpu/nvk/build/src/nouveau/compiler/latencies",
            "../../target/gpu/nvk/build/src/nouveau/compiler/nak_bindings.rs",
            "../../target/gpu/nvk/build/src/nouveau/headers/lib.rs",
            "../../target/gpu/nvk/build/src/nouveau/nil/nil_bindings.rs",
            "../../third_party/mesa/src/compiler/rust",
            "../../third_party/mesa/src/nouveau/compiler",
            "../../third_party/mesa/src/nouveau/headers/nv_push_rs",
            "../../third_party/mesa/src/nouveau/nil",
            "../../third_party/mesa/src/nouveau/rust",
            "../../rust-toolchain.toml",
        ],
    );
}
