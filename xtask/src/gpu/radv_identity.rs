//! Effective RADV inputs shared by xtask and the native Cargo admission guard.
use anyhow::{Context, Result, ensure};
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};
use std::{
    collections::BTreeMap,
    fs::{self, File},
    io,
    path::{Component, Path, PathBuf},
    process::Command,
};

pub const SCHEMA: u32 = 2;
pub const NATIVE_TARGET: &str = "x86_64-unknown-uefi";
pub const NATIVE_ABI: &str = "x86_64-pc-cygwin/LP64/AMD64-COFF/Win64";
pub const NATIVE_TOOLS: &[&str] = &[
    "archiver",
    "bindgen",
    "cbindgen",
    "clang",
    "clang++",
    "clang-headers",
    "glslang",
    "libclang",
    "linker",
    "mesa_clc",
    "meson",
    "ninja",
    "pkgconf",
    "python",
    "python-packages",
    "rustc",
    "symbols",
    "vtn_bindgen2",
];

/// What the drivers need and nothing else: no window system, no cache on
/// disk and no compiler of its own for the host tools, which `clc.rs` builds
/// when a driver needs them. `vulkan-drivers` is the drivers chosen. A
/// release build: NDEBUG drops NIR validation after every pass and NAK's
/// debug assertions, which cost the image compile time and heap; the host
/// compiler lane keeps them.
pub const OPTIONS: [&str; 20] = [
    "-Dcpp_rtti=false",
    "-Dgallium-drivers=",
    "-Dplatforms=",
    "-Dopengl=false",
    "-Dgles1=disabled",
    "-Dgles2=disabled",
    "-Dglx=disabled",
    "-Degl=disabled",
    "-Dgbm=disabled",
    "-Dllvm=disabled",
    "-Dzlib=disabled",
    "-Dzstd=disabled",
    "-Dshader-cache=disabled",
    "-Dmesa-clc=system",
    "-Dprecomp-compiler=system",
    "-Dvulkan-layers=",
    "-Dtools=",
    "-Dvideo-codecs=",
    "-Dexpat=disabled",
    "-Dbuildtype=release",
];
/// The Meson options only ANV reads, which the host test (`anv.rs`) builds
/// with too.
pub const ANV_OPTIONS: [&str; 2] = ["-Dintel-rt=disabled", "-Dintel-elk=false"];
pub const RADV_OPTIONS: [&str; 1] = ["-Damd-use-llvm=false"];
pub const LIBDRM_VERSION: &str = "2.4.133";

pub fn native_options(listed: &str) -> Result<Vec<String>> {
    let drivers = listed.lines().collect::<Vec<_>>();
    ensure!(
        matches!(
            drivers.as_slice(),
            ["nouveau", "amd"] | ["nouveau", "intel", "amd"]
        ),
        "unsupported native Vulkan driver list for RADV"
    );
    let mut options: Vec<String> = OPTIONS.map(str::to_owned).into();
    options.push(format!("-Dvulkan-drivers={}", drivers.join(",")));
    if drivers.contains(&"intel") {
        options.extend(ANV_OPTIONS.map(str::to_owned));
    }
    options.extend(RADV_OPTIONS.map(str::to_owned));
    Ok(options)
}

/// Explicit compiler search paths and Python import overrides would bypass
/// the recorded SDK and the generator environment.
pub fn check_environment() -> Result<()> {
    for variable in [
        "CPATH",
        "C_INCLUDE_PATH",
        "CPLUS_INCLUDE_PATH",
        "OBJC_INCLUDE_PATH",
        "PYTHONHOME",
        "PYTHONPATH",
        "LD_PRELOAD",
        "DYLD_INSERT_LIBRARIES",
    ] {
        ensure!(
            std::env::var_os(variable).is_none_or(|value| value.is_empty()),
            "unset {variable} before building or linking native RADV"
        );
    }
    Ok(())
}

const SUBMODULES: &[(&str, &str)] = &[
    ("mesa", "meson.build"),
    ("libdrm", "amdgpu/amdgpu_device.c"),
    ("llvm", "llvm/include/llvm/IR/Module.h"),
];
const RECIPES: &[&str] = &[
    "rust-toolchain.toml",
    "xtask/src/clang.rs",
    "xtask/src/gpu/clc.rs",
    "xtask/src/gpu/llvm.rs",
    "xtask/src/gpu/nvk.rs",
    "xtask/src/gpu/radv_identity.rs",
    "xtask/src/gpu/support.rs",
    "xtask/src/gpu/sysroot.rs",
    "xtask/src/gpu/toolchain.rs",
];

pub type ToolPaths = BTreeMap<String, PathBuf>;

#[derive(Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Source {
    pub pin: String,
    pub tree: String,
    pub checkout_sha256: String,
    pub patches: BTreeMap<String, String>,
    pub sparse_sha256: Option<String>,
}

#[derive(Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct RadvBuildIdentity {
    pub schema: u32,
    pub target: String,
    pub abi: String,
    pub host: String,
    pub libdrm_version: String,
    pub options: Vec<String>,
    pub sources: BTreeMap<String, Source>,
    pub compatibility: BTreeMap<String, String>,
    pub tools: BTreeMap<String, String>,
}

impl RadvBuildIdentity {
    pub fn collect(
        root: &Path,
        target: &str,
        abi: &str,
        options: Vec<String>,
        paths: &ToolPaths,
    ) -> Result<Self> {
        ensure!(
            options.iter().any(|arg| arg == "-Damd-use-llvm=false")
                && options
                    .iter()
                    .filter(|arg| arg.starts_with("-Damd-use-llvm="))
                    .count()
                    == 1
                && !options
                    .iter()
                    .any(|arg| arg.starts_with("-Dradv-build-id=")),
            "RADV identity requires ACO and Meson options without a build-ID override"
        );
        if target == NATIVE_TARGET {
            ensure!(
                abi == NATIVE_ABI
                    && paths
                        .keys()
                        .map(String::as_str)
                        .eq(NATIVE_TOOLS.iter().copied()),
                "incomplete native RADV toolchain or unsupported target ABI"
            );
        }
        let mut sources = BTreeMap::new();
        for &(name, anchor) in SUBMODULES {
            let path = format!("third_party/{name}");
            let directory = root.join(&path);
            ensure!(
                directory.join(anchor).is_file() && directory.join(".git").exists(),
                "{path} is missing or incomplete, run `cargo xtask gpu fetch`"
            );
            let pin = git(root, &["rev-parse", &format!(":{path}")])?;
            let tree = git(&directory, &["rev-parse", "HEAD^{tree}"])?;
            ensure!(
                git_hash(&pin) && git_hash(&tree),
                "invalid {name} revision or tree"
            );
            sources.insert(
                name.to_owned(),
                Source {
                    pin,
                    tree,
                    checkout_sha256: source_binding(&directory)?,
                    patches: patch_binding(&root.join("third_party/patches").join(name))?,
                    sparse_sha256: Some(file_sha256(&root.join(format!("{path}.sparse")))?),
                },
            );
        }

        let mut compatibility = BTreeMap::new();
        for path in RECIPES.iter().copied().chain([
            "crates/stela-driver-gpu/src/compat/libc",
            "crates/stela-driver-gpu/src/compat/llvm",
            "crates/stela-driver-gpu/src/compat/mesa",
        ]) {
            compatibility.insert(path.to_owned(), path_binding(&root.join(path))?);
        }
        if target != NATIVE_TARGET {
            for path in ["xtask/src/gpu/hosted.rs", "xtask/src/gpu/radv.rs"] {
                compatibility.insert(path.to_owned(), file_sha256(&root.join(path))?);
            }
        }
        let mut tools = BTreeMap::new();
        #[cfg(target_os = "linux")]
        let mut runtime_files = BTreeMap::new();
        for (role, path) in paths {
            let path = root.join(path);
            tools.insert(
                role.clone(),
                path_binding(&path)
                    .with_context(|| format!("identifying RADV {role} at {}", path.display()))?,
            );
            #[cfg(target_os = "linux")]
            for (name, dependency) in dynamic_libraries(&path)? {
                let real = dependency.canonicalize()?;
                if !runtime_files.contains_key(&real) {
                    runtime_files.insert(real.clone(), file_sha256(&real)?);
                }
                tools.insert(
                    format!("{role}/runtime/{name}"),
                    runtime_files[&real].clone(),
                );
            }
        }
        Ok(Self {
            schema: SCHEMA,
            target: target.to_owned(),
            abi: abi.to_owned(),
            host: format!("{}-{}", std::env::consts::ARCH, std::env::consts::OS),
            libdrm_version: LIBDRM_VERSION.to_owned(),
            options,
            sources,
            compatibility,
            tools,
        })
    }

    pub fn build_id(&self) -> Result<String> {
        let mut hash = Sha256::new();
        hash.update(b"stela-radv-build-identity\0");
        hash.update(serde_json::to_vec(self)?);
        Ok(format!("{:x}", hash.finalize())[..40].to_owned())
    }

    pub fn mesa_version(&self) -> &str {
        &self.sources["mesa"].tree
    }
}

pub fn git(directory: &Path, args: &[&str]) -> Result<String> {
    let output = Command::new("git")
        .current_dir(directory)
        .env("GIT_NO_LAZY_FETCH", "1")
        .args(args)
        .output()
        .context("starting git to identify RADV sources")?;
    ensure!(
        output.status.success(),
        "identifying RADV sources in {} with git {args:?}: {}",
        directory.display(),
        String::from_utf8_lossy(&output.stderr).trim()
    );
    Ok(String::from_utf8(output.stdout)?.trim().to_owned())
}

fn git_hash(value: &str) -> bool {
    matches!(value.len(), 40 | 64)
        && value
            .bytes()
            .all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'))
}

pub fn file_sha256(path: &Path) -> Result<String> {
    let mut file = File::open(path).with_context(|| format!("opening {}", path.display()))?;
    let mut hash = Sha256::new();
    io::copy(&mut file, &mut hash).with_context(|| format!("reading {}", path.display()))?;
    Ok(format!("{:x}", hash.finalize()))
}

fn path_binding(path: &Path) -> Result<String> {
    if fs::metadata(path)
        .with_context(|| format!("identifying {}", path.display()))?
        .is_dir()
    {
        source_binding(path)
    } else {
        file_sha256(path)
    }
}

#[cfg(target_os = "linux")]
pub fn dynamic_libraries(path: &Path) -> Result<BTreeMap<String, PathBuf>> {
    use std::io::Read;
    if path.is_dir() {
        return Ok(BTreeMap::new());
    }
    let mut magic = [0; 4];
    if File::open(path)?.read(&mut magic)? != 4 || magic != *b"\x7fELF" {
        return Ok(BTreeMap::new());
    }
    let output = Command::new("ldd").arg(path).env("LC_ALL", "C").output()?;
    let stdout = String::from_utf8(output.stdout)?;
    let stderr = String::from_utf8(output.stderr)?;
    if !output.status.success() {
        ensure!(
            stderr.contains("not a dynamic executable") || stdout.contains("statically linked"),
            "cannot identify dynamic dependencies of {}: {stderr}",
            path.display()
        );
        return Ok(BTreeMap::new());
    }
    let mut libraries = BTreeMap::new();
    for line in stdout.lines() {
        let words = line.split_whitespace().collect::<Vec<_>>();
        match words.as_slice() {
            [name, "=>", dependency, ..] => {
                ensure!(
                    Path::new(dependency).is_absolute(),
                    "unresolved {name} for {}",
                    path.display()
                );
                libraries.insert((*name).to_owned(), PathBuf::from(dependency));
            }
            [loader, _] if Path::new(loader).is_absolute() => {
                let loader = PathBuf::from(loader);
                let name = loader
                    .file_name()
                    .and_then(|name| name.to_str())
                    .context("ELF loader name")?;
                libraries.insert(name.to_owned(), loader);
            }
            [name, _] if name.starts_with("linux-vdso") => (),
            ["statically", "linked"] => (),
            _ => anyhow::bail!(
                "cannot identify dynamic dependency for {}: {line}",
                path.display()
            ),
        }
    }
    Ok(libraries)
}

/// The same discovery order used by fetch to apply each patch series.
pub fn patch_paths(directory: &Path) -> Result<Vec<PathBuf>> {
    let entries = match fs::read_dir(directory) {
        Ok(entries) => entries,
        Err(error) if error.kind() == io::ErrorKind::NotFound => return Ok(Vec::new()),
        Err(error) => return Err(error).with_context(|| directory.display().to_string()),
    };
    let mut paths = Vec::new();
    for entry in entries {
        let path = entry?.path();
        if path.extension().is_some_and(|ext| ext == "patch") {
            ensure!(
                fs::symlink_metadata(&path)?.is_file(),
                "{} is not a regular patch",
                path.display()
            );
            paths.push(path);
        }
    }
    paths.sort();
    Ok(paths)
}

fn patch_binding(directory: &Path) -> Result<BTreeMap<String, String>> {
    patch_paths(directory)?
        .into_iter()
        .map(|path| {
            let name = path
                .file_name()
                .and_then(|name| name.to_str())
                .with_context(|| format!("patch path is not UTF-8: {}", path.display()))?;
            Ok((name.to_owned(), file_sha256(&path)?))
        })
        .collect()
}

/// Bind all materialized files, including local edits and untracked inputs.
/// Git metadata and generated Python bytecode are outside the source tree.
pub fn source_binding(root: &Path) -> Result<String> {
    fn walk(root: &Path, directory: &Path, files: &mut BTreeMap<String, String>) -> Result<()> {
        for entry in
            fs::read_dir(directory).with_context(|| format!("reading {}", directory.display()))?
        {
            let entry = entry?;
            if [".git", "__pycache__", ".wraplock"]
                .iter()
                .any(|name| entry.file_name() == *name)
            {
                continue;
            }
            let path = entry.path();
            let kind = entry.file_type()?;
            if kind.is_dir() {
                walk(root, &path, files)?;
                continue;
            }
            let relative = path.strip_prefix(root)?;
            let name = relative
                .iter()
                .map(|part| part.to_str().context("RADV input path is not UTF-8"))
                .collect::<Result<Vec<_>>>()?
                .join("/");
            let value = if kind.is_symlink() {
                let target = fs::read_link(&path)?;
                let mut depth = relative.components().count() - 1;
                for part in target.components() {
                    match part {
                        Component::Normal(_) => depth += 1,
                        Component::ParentDir if depth > 0 => depth -= 1,
                        Component::CurDir => (),
                        _ => anyhow::bail!("RADV input link escapes its tree: {}", path.display()),
                    }
                }
                format!(
                    "link:{}",
                    target.to_str().context("RADV input link is not UTF-8")?
                )
            } else {
                ensure!(
                    kind.is_file(),
                    "unsupported RADV input file {}",
                    path.display()
                );
                format!("file:{}", file_sha256(&path)?)
            };
            files.insert(name, value);
        }
        Ok(())
    }
    let mut files = BTreeMap::new();
    walk(root, root, &mut files)?;
    Ok(format!("{:x}", Sha256::digest(serde_json::to_vec(&files)?)))
}

#[allow(dead_code)] // Called by the Cargo build scripts.
pub fn watch_workspace(root: &Path) {
    for &(name, _) in SUBMODULES {
        for name in [
            format!("third_party/{name}"),
            format!("third_party/{name}.sparse"),
            format!("third_party/patches/{name}"),
        ] {
            println!("cargo:rerun-if-changed={}", root.join(name).display());
        }
    }
    for path in RECIPES
        .iter()
        .copied()
        .chain(["crates/stela-driver-gpu/src/compat"])
    {
        println!("cargo:rerun-if-changed={}", root.join(path).display());
    }
    if let Ok(index) = git(
        root,
        &["rev-parse", "--path-format=absolute", "--git-path", "index"],
    ) {
        println!("cargo:rerun-if-changed={index}");
    }
}

/// Resolve an explicitly selected program or a name on PATH.
pub fn program(name: &std::ffi::OsStr) -> Result<PathBuf> {
    let path = Path::new(name);
    if path.components().count() > 1 || path.is_absolute() {
        ensure!(path.is_file(), "RADV tool {} is missing", path.display());
        return Ok(path.to_path_buf());
    }
    let path_env = std::env::var_os("PATH").context("PATH is missing")?;
    for directory in std::env::split_paths(&path_env) {
        for candidate in [
            directory.join(path),
            directory
                .join(path)
                .with_extension(std::env::consts::EXE_EXTENSION),
        ] {
            if candidate.is_file() {
                return Ok(candidate);
            }
        }
    }
    anyhow::bail!("RADV tool {} is missing from PATH", path.display())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn write(root: &Path, name: &str, contents: &str) {
        let path = root.join(name);
        fs::create_dir_all(path.parent().unwrap()).unwrap();
        fs::write(path, contents).unwrap();
    }

    fn fixture(root: &Path) {
        git(root, &["init", "-q"]).unwrap();
        for &(name, anchor) in SUBMODULES {
            let relative = format!("third_party/{name}");
            write(root, &format!("{relative}/{anchor}"), "source");
            write(root, &format!("{relative}.sparse"), "/source\n");
            let child = root.join(&relative);
            git(&child, &["init", "-q"]).unwrap();
            git(&child, &["add", "."]).unwrap();
            git(
                &child,
                &[
                    "-c",
                    "user.name=Fixture",
                    "-c",
                    "user.email=fixture@localhost",
                    "commit",
                    "-qm",
                    "fixture",
                ],
            )
            .unwrap();
            let head = git(&child, &["rev-parse", "HEAD"]).unwrap();
            git(
                root,
                &[
                    "update-index",
                    "--add",
                    "--cacheinfo",
                    &format!("160000,{head},{relative}"),
                ],
            )
            .unwrap();
        }
        for path in RECIPES {
            write(root, path, "recipe");
        }
        for part in ["mesa/radv_nir_options.c", "libc/libc.c", "llvm/runtime.cpp"] {
            write(
                root,
                &format!("crates/stela-driver-gpu/src/compat/{part}"),
                "compat",
            );
        }
        write(root, "third_party/patches/mesa/0001-example.patch", "patch");
        write(root, "sdk/clang", "tool");
    }

    #[test]
    fn effective_identity_binds_sources_patches_nir_and_toolchain_and_survives_relocation() {
        let parent = tempfile::tempdir().unwrap();
        let root = parent.path().join("checkout");
        fs::create_dir(&root).unwrap();
        fixture(&root);
        let tools = NATIVE_TOOLS
            .iter()
            .map(|name| (name.to_string(), "sdk/clang".into()))
            .collect();
        let options = native_options("nouveau\namd\n").unwrap();
        let identity = |root: &Path, target: &str, abi: &str, options: Vec<String>| {
            RadvBuildIdentity::collect(root, target, abi, options, &tools)
                .unwrap()
                .build_id()
                .unwrap()
        };
        let native = |root: &Path| identity(root, NATIVE_TARGET, NATIVE_ABI, options.clone());
        let base = native(&root);
        assert_eq!(base, native(&root));
        assert_eq!(base.len(), 40);

        for file in [
            "third_party/mesa/meson.build",
            "third_party/patches/mesa/0001-example.patch",
            "third_party/llvm/llvm/include/llvm/IR/Module.h",
            "third_party/libdrm/amdgpu/amdgpu_device.c",
            "crates/stela-driver-gpu/src/compat/mesa/radv_nir_options.c",
            "sdk/clang",
        ] {
            let original = fs::read(root.join(file)).unwrap();
            write(&root, file, "change");
            assert_ne!(base, native(&root), "{file}");
            fs::write(root.join(file), original).unwrap();
        }
        write(
            &root,
            "third_party/mesa/untracked-generated-input.h",
            "input",
        );
        assert_ne!(base, native(&root));
        fs::remove_file(root.join("third_party/mesa/untracked-generated-input.h")).unwrap();

        let mut other = options.clone();
        other.push("-Dbuildtype=debug".to_owned());
        assert_ne!(base, identity(&root, NATIVE_TARGET, NATIVE_ABI, other));

        for recipe in ["xtask/src/gpu/hosted.rs", "xtask/src/gpu/radv.rs"] {
            write(&root, recipe, "hosted recipe");
        }
        assert_ne!(
            base,
            identity(
                &root,
                "hosted-x86_64-linux",
                "hosted-vulkan",
                options.clone()
            )
        );
        assert!(
            RadvBuildIdentity::collect(&root, NATIVE_TARGET, "wrong-abi", options.clone(), &tools)
                .is_err()
        );

        let moved = parent.path().join("moved-checkout");
        fs::rename(root, &moved).unwrap();
        assert_eq!(base, native(&moved));
        fs::remove_file(moved.join("third_party/mesa/meson.build")).unwrap();
        assert!(
            RadvBuildIdentity::collect(
                &moved,
                NATIVE_TARGET,
                NATIVE_ABI,
                native_options("nouveau\namd").unwrap(),
                &tools,
            )
            .is_err()
        );
    }
}
