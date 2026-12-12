#[cfg(feature = "amdgpu-port")]
#[path = "build/amdgpu.rs"]
mod amdgpu;
#[cfg(feature = "linux-drm")]
#[path = "build/image.rs"]
mod image;
#[cfg(feature = "linux-drm")]
#[path = "build/imports.rs"]
mod imports;
#[cfg(any(feature = "nouveau-port", feature = "xe-port"))]
#[path = "build/kbuild.rs"]
mod kbuild;
#[cfg(feature = "linux-kernel")]
#[path = "build/native.rs"]
mod native;
#[cfg(feature = "nouveau-port")]
#[path = "build/nouveau.rs"]
mod nouveau;
#[path = "build/nouveau_firmware.rs"]
mod nouveau_firmware;
#[cfg(feature = "xe-port")]
#[path = "build/xe.rs"]
mod xe;

#[allow(dead_code)]
#[path = "../../xtask/src/gpu/radv_archive.rs"]
mod radv_archive;
#[allow(dead_code)] // The shared modules also contain xtask-only build functions.
#[path = "../../xtask/src/gpu/radv_identity.rs"]
mod radv_identity;

/// The Vulkan drivers `cargo xtask gpu nvk` linked into the image's archives,
/// as it lists them beside them: with `metal-linked`, Intel's sets
/// `stela_vulkan_intel` and AMD's `stela_vulkan_amd`, so the crate names only
/// loader entries the image holds. NVK is always there.
fn vulkan_drivers() {
    const OPTIONAL: [(&str, &str); 2] =
        [("intel", "stela_vulkan_intel"), ("amd", "stela_vulkan_amd")];
    for (_, cfg) in OPTIONAL {
        println!("cargo:rustc-check-cfg=cfg({cfg})");
    }
    println!("cargo:rerun-if-env-changed=STELA_RELEASE");
    if std::env::var_os("CARGO_FEATURE_METAL_LINKED").is_none() {
        return;
    }
    let list = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("../../target/gpu/nvk/vulkan-drivers");
    println!("cargo:rerun-if-changed={}", list.display());
    let listed = std::fs::read_to_string(&list).unwrap_or_default();
    if cfg!(feature = "experimental-amd") {
        assert!(
            !std::env::var_os("STELA_RELEASE").is_some_and(|value| !value.is_empty()),
            "experimental-amd is unavailable when STELA_RELEASE is set"
        );
        assert_eq!(
            std::env::var("TARGET").as_deref(),
            Ok("x86_64-unknown-uefi"),
            "experimental-amd requires the x86_64-unknown-uefi target"
        );
        assert!(
            listed.lines().any(|driver| driver == "amd"),
            "experimental-amd requires RADV in {} (build with `cargo xtask boot build --experimental-amd`)",
            list.display()
        );
    }
    let directory = list.parent().expect("Vulkan archive directory");
    if listed.lines().any(|driver| driver == "amd") {
        let root = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../..");
        radv_archive::watch_cargo(&root, directory);
        radv_archive::verify_cargo(&root, directory, &listed, &std::env::var("TARGET").expect("set by Cargo"))
            .unwrap_or_else(|error| panic!("native RADV admission failed: {error:#}. Rebuild with `cargo xtask boot build --experimental-amd`"));
    }
    for (name, cfg) in OPTIONAL {
        if listed.lines().any(|linked| linked == name) {
            println!("cargo:rustc-cfg={cfg}");
        }
    }
}

fn main() {
    nouveau_firmware::validate();
    vulkan_drivers();
    // Active ports declare their native source inputs below. Without this
    // baseline Cargo watches every vendored file even when no C port is used.
    println!("cargo:rerun-if-changed=build.rs");
    #[cfg(feature = "amdgpu-port")]
    amdgpu::tables();
    #[cfg(feature = "xe-port")]
    xe::tables();
    // Clippy reads Rust and links nothing, so it needs no C objects.
    println!("cargo:rerun-if-env-changed=CLIPPY_ARGS");
    #[cfg(feature = "linux-kernel")]
    if std::env::var_os("CLIPPY_ARGS").is_some() {
        let tests = stela_c_build::linux_build::Tests::default();
        tests.write();
        return;
    }
    #[cfg(feature = "linux-kernel")]
    let (linux, mut tests) = (
        native::Linux::new(),
        stela_c_build::linux_build::Tests::default(),
    );
    #[cfg(feature = "linux-kernel")]
    linux.tests(&mut tests);
    #[cfg(feature = "linux-drm")]
    {
        let drivers = vec![
            #[cfg(feature = "nouveau-port")]
            nouveau::port(&linux),
            #[cfg(feature = "xe-port")]
            xe::port(&linux),
            #[cfg(feature = "amdgpu-port")]
            amdgpu::port(&linux),
        ];
        image::link(&linux, drivers);
    }
    #[cfg(feature = "linux-kernel")]
    tests.write();
}
