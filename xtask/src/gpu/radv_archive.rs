//! Admission and publication of the native RADV archive cohort.
use super::radv_identity::{self, NATIVE_ABI, NATIVE_TARGET, RadvBuildIdentity, ToolPaths};
use anyhow::{Context, Result, ensure};
use object::{
    Architecture, BinaryFormat, Object, ObjectSection, ObjectSymbol, RelocationTarget, SectionKind,
    read::archive::ArchiveFile,
};
use serde::{Deserialize, Serialize};
use serde_json::Value;
use std::{
    collections::{BTreeMap, BTreeSet},
    fs::{self, File},
    io::ErrorKind,
    path::Path,
};

pub const MANIFEST: &str = "radv-provenance.json";
pub const LOCATORS: &str = "radv-tool-paths.json";
pub const ARCHIVES: [&str; 3] = ["libstela-vulkan.a", "libstela-nvk.a", "libstela-llvm.a"];
pub const PHYSICAL: &str = "_radv_physical_device_c_o.o";
const REQUIRED: [&str; 3] = [
    "radv_icdGetInstanceProcAddr",
    "stela_radv_nir_options",
    "amdgpu_device_initialize",
];
const BUILD_OPTIONS: &str = "build/meson-info/intro-buildoptions.json";
const MACHINES: &str = "build/meson-info/intro-machines.json";
const VERSION_HEADER: &str = "build/src/git_sha1.h";

#[derive(Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Manifest {
    pub identity: RadvBuildIdentity,
    pub build_id: String,
    pub archives: BTreeMap<String, String>,
    pub generated: BTreeMap<String, String>,
}

pub fn read(directory: &Path) -> Result<Manifest> {
    read_json(&directory.join(MANIFEST)).context("missing or malformed RADV archive provenance")
}

fn read_json<T: serde::de::DeserializeOwned>(path: &Path) -> Result<T> {
    serde_json::from_slice(&fs::read(path).with_context(|| format!("reading {}", path.display()))?)
        .with_context(|| format!("parsing {}", path.display()))
}

pub fn lock(directory: &Path) -> Result<File> {
    let gpu = directory.parent().context("GPU build directory")?;
    fs::create_dir_all(gpu)?;
    let file = File::options()
        .read(true)
        .write(true)
        .create(true)
        .truncate(false)
        .open(gpu.join(".radv.lock"))?;
    file.lock()?;
    Ok(file)
}

fn generated_config(directory: &Path, identity: &RadvBuildIdentity, id: &str) -> Result<()> {
    let options: Vec<Value> = read_json(&directory.join(BUILD_OPTIONS))?;
    let actual: BTreeMap<_, _> = options
        .iter()
        .filter_map(|option| Some((option["name"].as_str()?, &option["value"])))
        .collect();
    for option in identity
        .options
        .iter()
        .cloned()
        .chain([format!("-Dradv-build-id={id}")])
    {
        let (name, expected) = option
            .strip_prefix("-D")
            .and_then(|value| value.split_once('='))
            .with_context(|| format!("invalid Mesa option {option}"))?;
        let value = actual
            .get(name)
            .with_context(|| format!("Meson did not report {name}"))?;
        #[expect(
            clippy::cmp_owned,
            reason = "Meson non-string values use JSON spelling"
        )]
        let matches = match value {
            Value::Array(values) => values.iter().map(Value::as_str).eq(expected
                .split(',')
                .filter(|part| !part.is_empty())
                .map(Some)),
            Value::String(value) => value == expected,
            _ => value.to_string() == expected,
        };
        ensure!(matches, "Meson {name} is {value}, expected {expected:?}");
    }
    let machine: Value = read_json(&directory.join(MACHINES))?;
    for (key, expected) in [
        ("system", "linux"),
        ("cpu_family", "x86_64"),
        ("endian", "little"),
    ] {
        ensure!(
            machine["host"][key] == expected,
            "unexpected Mesa cross-probe machine {key}"
        );
    }
    let version = fs::read_to_string(directory.join(VERSION_HEADER))?;
    ensure!(
        version.trim()
            == format!(
                "#define MESA_GIT_SHA1 \" (git-{})\"",
                &identity.mesa_version()[..10]
            ),
        "Mesa generated version header does not match the effective source tree"
    );
    Ok(())
}

pub fn inspect_archives(directory: &Path, id: &str) -> Result<BTreeMap<String, String>> {
    let mut required = BTreeSet::from(REQUIRED);
    let mut physical = 0;
    let mut archive_digests = BTreeMap::new();
    for name in ARCHIVES {
        let path = directory.join(name);
        let bytes = fs::read(&path).with_context(|| format!("reading {}", path.display()))?;
        let archive =
            ArchiveFile::parse(&*bytes).with_context(|| format!("parsing {}", path.display()))?;
        let mut members = 0;
        for member in archive.members() {
            let member = member?;
            let file = object::File::parse(member.data(&*bytes)?)?;
            members += 1;
            ensure!(
                file.format() == BinaryFormat::Coff && file.architecture() == Architecture::X86_64,
                "{name} must contain AMD64 COFF objects"
            );
            if name == ARCHIVES[2] {
                continue;
            }
            let mut has_physical = false;
            for symbol in file
                .symbols()
                .filter(|s| s.is_definition() && s.is_global())
            {
                if let Ok(symbol) = symbol.name() {
                    required.remove(symbol);
                    has_physical |= symbol == "create_drm_physical_device";
                }
            }
            if has_physical || member.name().ends_with(PHYSICAL.as_bytes()) {
                ensure!(
                    has_physical
                        && member.name().ends_with(PHYSICAL.as_bytes())
                        && name == ARCHIVES[0],
                    "unexpected RADV physical-device object"
                );
                physical += 1;
                ensure!(
                    references_build_id(&file, id),
                    "RADV physical-device object lacks the expected build-ID override {id}"
                );
            }
        }
        ensure!(members > 0, "empty native archive {name}");
        archive_digests.insert(
            name.to_owned(),
            format!("{:x}", sha2::Sha256::digest(&bytes)),
        );
    }
    ensure!(
        physical == 1,
        "expected exactly one linked RADV physical-device object, found {physical}"
    );
    ensure!(
        required.is_empty(),
        "missing native RADV definitions: {required:?}"
    );
    Ok(archive_digests)
}

/// Require a code relocation to the override in the linked translation
/// unit. A copy of the ID in unused data or an unrelated archive member
/// cannot establish that RADV uses it.
fn references_build_id(file: &object::File<'_>, id: &str) -> bool {
    let needle = format!("{id}\0");
    file.sections()
        .filter(|section| section.kind() == SectionKind::Text)
        .flat_map(|section| section.relocations())
        .any(|(_, relocation)| {
            let RelocationTarget::Symbol(index) = relocation.target() else {
                return false;
            };
            let Ok(symbol) = file.symbol_by_index(index) else {
                return false;
            };
            let Some(section) = symbol
                .section_index()
                .and_then(|i| file.section_by_index(i).ok())
            else {
                return false;
            };
            if !section.name().is_ok_and(|name| name.starts_with(".rdata")) {
                return false;
            }
            let Some(offset) = symbol
                .address()
                .checked_sub(section.address())
                .and_then(|offset| usize::try_from(offset).ok())
            else {
                return false;
            };
            section
                .data()
                .ok()
                .and_then(|bytes| bytes.get(offset..))
                .is_some_and(|bytes| bytes.starts_with(needle.as_bytes()))
        })
}

fn generated_digests(
    directory: &Path,
    paths: impl IntoIterator<Item = String>,
) -> Result<BTreeMap<String, String>> {
    use std::path::Component;
    paths
        .into_iter()
        .map(|path| {
            ensure!(
                path.starts_with("build/")
                    && Path::new(&path)
                        .components()
                        .all(|part| matches!(part, Component::Normal(_))),
                "invalid native RADV generated path {path}"
            );
            let sha = radv_identity::file_sha256(&directory.join(&path))?;
            Ok((path, sha))
        })
        .collect()
}

pub fn provenance(
    directory: &Path,
    archive_directory: &Path,
    identity: RadvBuildIdentity,
    generated: Vec<String>,
) -> Result<Manifest> {
    let build_id = identity.build_id()?;
    generated_config(directory, &identity, &build_id)?;
    let archives = inspect_archives(archive_directory, &build_id)?;
    let generated = generated_digests(directory, generated)?;
    ensure!(
        generated.contains_key(VERSION_HEADER),
        "missing generated Mesa version header"
    );
    Ok(Manifest {
        identity,
        build_id,
        archives,
        generated,
    })
}

pub fn verify(directory: &Path, expected: &RadvBuildIdentity) -> Result<Manifest> {
    let manifest = read(directory)?;
    ensure!(
        manifest.identity == *expected,
        "stale RADV archive or mismatched effective build inputs"
    );
    ensure!(
        manifest.build_id == expected.build_id()?,
        "incorrect RADV build identity"
    );
    generated_config(directory, expected, &manifest.build_id)?;
    ensure!(
        manifest.generated.contains_key(VERSION_HEADER)
            && generated_digests(directory, manifest.generated.keys().cloned())?
                == manifest.generated,
        "stale or modified generated Mesa inputs"
    );
    ensure!(
        inspect_archives(directory, &manifest.build_id)? == manifest.archives,
        "native RADV archive checksum mismatch"
    );
    Ok(manifest)
}

#[allow(dead_code)] // Called by the Cargo build scripts.
pub fn verify_cargo(root: &Path, directory: &Path, listed: &str, target: &str) -> Result<()> {
    ensure!(
        target == NATIVE_TARGET,
        "native RADV requires {NATIVE_TARGET}"
    );
    let lock_path = directory
        .parent()
        .context("GPU build directory")?
        .join(".radv.lock");
    let _lock = match File::open(&lock_path) {
        Ok(lock) => {
            lock.lock_shared()?;
            Some(lock)
        }
        Err(error) if error.kind() == ErrorKind::NotFound => None,
        Err(error) => return Err(error.into()),
    };
    let manifest = read(directory)?;
    let paths: ToolPaths =
        read_json(&directory.join(LOCATORS)).context("missing or malformed RADV tool locations")?;
    ensure!(
        manifest.identity.schema == radv_identity::SCHEMA
            && manifest.identity.target == NATIVE_TARGET
            && manifest.identity.abi == NATIVE_ABI,
        "unsupported RADV identity schema, target or ABI"
    );
    let options = radv_identity::native_options(listed)?;
    ensure!(
        manifest.identity.options == options,
        "native Vulkan driver list and RADV provenance disagree"
    );
    radv_identity::check_environment()?;
    if let Some(clang) = std::env::var_os("CLANG") {
        let actual = radv_identity::program(&clang)?;
        ensure!(
            radv_identity::file_sha256(&actual)?
                == radv_identity::file_sha256(
                    &root.join(
                        paths
                            .get("clang")
                            .context("RADV clang locator is missing")?
                    )
                )?,
            "Cargo CLANG differs from the native RADV toolchain"
        );
    }
    for path in paths.values() {
        let path = root.join(path);
        println!("cargo:rerun-if-changed={}", path.display());
        #[cfg(target_os = "linux")]
        for library in radv_identity::dynamic_libraries(&path)?.values() {
            println!("cargo:rerun-if-changed={}", library.display());
        }
    }
    for path in manifest.generated.keys() {
        println!("cargo:rerun-if-changed={}", directory.join(path).display());
    }
    let expected = RadvBuildIdentity::collect(root, NATIVE_TARGET, NATIVE_ABI, options, &paths)?;
    verify(directory, &expected)?;
    Ok(())
}

#[allow(dead_code)] // Called by the Cargo build scripts.
pub fn watch_cargo(root: &Path, directory: &Path) {
    radv_identity::watch_workspace(root);
    for variable in [
        "CLANG",
        "LD_LIBRARY_PATH",
        "DYLD_LIBRARY_PATH",
        "CPATH",
        "C_INCLUDE_PATH",
        "CPLUS_INCLUDE_PATH",
        "OBJC_INCLUDE_PATH",
        "PYTHONHOME",
        "PYTHONPATH",
        "LD_PRELOAD",
        "DYLD_INSERT_LIBRARIES",
    ] {
        println!("cargo:rerun-if-env-changed={variable}");
    }
    for path in ARCHIVES
        .into_iter()
        .chain([MANIFEST, LOCATORS, BUILD_OPTIONS, MACHINES])
    {
        println!("cargo:rerun-if-changed={}", directory.join(path).display());
    }
}

/// The archive index also catches an AMD archive paired with a driver list
/// that omits AMD, including direct builds of stela-mesa.
#[allow(dead_code)] // Called by stela-mesa/build.rs.
pub fn contains_radv(directory: &Path) -> Result<bool> {
    for name in &ARCHIVES[..2] {
        let path = directory.join(name);
        let bytes = match fs::read(&path) {
            Ok(bytes) => bytes,
            Err(error) if error.kind() == ErrorKind::NotFound => continue,
            Err(error) => return Err(error.into()),
        };
        if let Some(symbols) = ArchiveFile::parse(&*bytes)?.symbols()? {
            for symbol in symbols {
                if symbol?.name() == REQUIRED[0].as_bytes() {
                    return Ok(true);
                }
            }
        }
    }
    Ok(false)
}

use sha2::Digest;

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rejects_missing_malformed_and_incompatible_provenance() {
        let root = tempfile::tempdir().unwrap();
        let dir = root.path().join("nvk");
        fs::create_dir(&dir).unwrap();
        assert!(
            verify_cargo(root.path(), &dir, "nouveau\namd\n", NATIVE_TARGET)
                .unwrap_err()
                .to_string()
                .contains("missing or malformed RADV archive provenance")
        );
        fs::write(dir.join(MANIFEST), b"{invalid").unwrap();
        assert!(verify_cargo(root.path(), &dir, "nouveau\namd\n", NATIVE_TARGET).is_err());
        assert!(
            verify_cargo(root.path(), &dir, "nouveau\namd\n", "aarch64-unknown-uefi")
                .unwrap_err()
                .to_string()
                .contains("requires x86_64-unknown-uefi")
        );
    }
}
