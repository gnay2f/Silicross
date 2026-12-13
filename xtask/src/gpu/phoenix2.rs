//! Reproduce the Phoenix2 execution model in new processes without a DRM device.
use super::radv_identity::{RadvBuildIdentity, file_sha256, program};
use anyhow::{Context, Result, ensure};
use serde_json::{Value, json};
use std::{
    ffi::OsStr,
    fs,
    path::Path,
    process::{Command, Stdio},
};

const SCENARIOS: [(&str, &str); 10] = [
    ("none", "qualified"),
    ("submit", "submission-refused"),
    ("incomplete", "missing-completion"),
    ("metadata", "submission-refused"),
    ("range", "submission-refused"),
    ("allocation", "allocation"),
    ("fence", "wait-refused"),
    ("sync", "submission-refused"),
    ("interrupt", "wait-refused"),
    ("readback", "readback-refused"),
];

/// Hide the host's device tree. Pass the preload only to the test process.
pub(super) fn isolated(shim: &Path) -> Command {
    let mut command = Command::new("timeout");
    command.args([
        "120",
        "bwrap",
        "--die-with-parent",
        "--unshare-user",
        "--unshare-pid",
        "--unshare-ipc",
        "--unshare-uts",
        "--ro-bind",
        "/",
        "/",
        "--dev",
        "/dev",
        "--proc",
        "/proc",
        "--tmpfs",
        "/sys",
        "--tmpfs",
        "/tmp",
        "--setenv",
        "MESA_SHADER_CACHE_DISABLE",
        "true",
        "--setenv",
        "LD_PRELOAD",
    ]);
    command
        .arg(shim)
        .arg("--")
        .env_remove("LD_PRELOAD")
        .stdin(Stdio::null());
    command
}

pub(super) fn qualify(
    build: &Path,
    output: &Path,
    fixture: &Path,
    shim: &Path,
    llvm: &Path,
    build_id: &str,
    identity: &RadvBuildIdentity,
) -> Result<()> {
    let root = crate::tools::root();
    let source = root.join("ally/tests/phoenix2-execute.ll");
    let bitcode = output.join("phoenix2-execute.bc");
    let assembler = program(OsStr::new("llvm-as"))?;
    crate::tools::exec(
        Command::new(&assembler)
            .arg(&source)
            .arg("-o")
            .arg(&bitcode),
    )?;
    let mut waves = Vec::new();
    for (wave, shader_digest) in [
        (
            "32",
            "d89a1640a8f7cd605d606592a68ad7dd21b9a93b3e767f09c8df8097ba5722d8",
        ),
        (
            "64",
            "984ff6e968b8707f0e7d6d047f8c66b1680d0e377bd34bc2476f6dd5019dd608",
        ),
    ] {
        let mut cases = Vec::new();
        for (scenario, outcome) in SCENARIOS {
            let mut evidence = None;
            for attempt in 1..=2 {
                let run = isolated(shim)
                    .arg(fixture)
                    .args(["phoenix2", "execute", wave, scenario])
                    .arg(&bitcode)
                    .env("AMDGPU_GPU_ID", "phoenix2")
                    .output()?;
                let stdout = std::str::from_utf8(&run.stdout)?;
                let stderr = String::from_utf8_lossy(&run.stderr);
                let log = output.join(format!("execution-wave{wave}-{scenario}-{attempt}.log"));
                fs::write(&log, format!("{stdout}{stderr}"))?;
                ensure!(
                    run.status.success(),
                    "wave{wave} {scenario}: {}\n{stderr}\n{stdout}",
                    run.status
                );
                let result = observed(stdout, outcome)?;
                ensure!(
                    evidence.as_ref().is_none_or(|first| *first == result),
                    "wave{wave} {scenario} was not reproducible"
                );
                evidence = Some(result);
            }
            let result = evidence.context("missing scenario evidence")?;
            ensure!(
                result["shader_sha256"] == shader_digest,
                "wave{wave} {scenario} did not produce the pinned executable"
            );
            cases.push(json!({"scenario": scenario, "evidence": result}));
        }
        waves.push(json!({"wave": wave, "cases": cases}));
    }
    let revision = super::support::capture(
        Command::new("git")
            .current_dir(root)
            .args(["rev-parse", "HEAD"]),
    )?;
    let status = super::support::capture(Command::new("git").current_dir(root).args([
        "status",
        "--porcelain",
        "--ignore-submodules=all",
    ]))?;
    let version = super::support::capture(Command::new(&assembler).arg("--version"))?;
    let llvm_version = version
        .lines()
        .find(|line| line.contains("LLVM version"))
        .context("llvm-as did not identify its version")?
        .trim();
    let shader_sources = [
        "phoenix2_execute.c",
        "phoenix2_execute.h",
        "phoenix2_isa.c",
        "phoenix2_model.c",
        "phoenix2_model.h",
        "phoenix2_shim.c",
        "radv_device.c",
    ]
    .into_iter()
    .map(|file| {
        Ok((
            file,
            file_sha256(&super::support::gpu().join("amd/tests").join(file))?,
        ))
    })
    .collect::<Result<std::collections::BTreeMap<_, _>>>()?;
    let receipt = json!({
        "schema": 1,
        "execution": "hosted CPU interpretation of a bounded GFX1103 ISA subset",
        "source_commit": revision.trim(),
        "source_clean": status.is_empty(),
        "fixture_sources_sha256": shader_sources,
        "radv_build_id": build_id,
        "identity": identity,
        "workload_sha256": file_sha256(&source)?,
        "bitcode_sha256": file_sha256(&bitcode)?,
        "llvm_as_version": llvm_version,
        "llvm_as_sha256": file_sha256(&assembler)?,
        "llvm_shared_sha256": file_sha256(llvm)?,
        "host_aco_archive_sha256": file_sha256(&build.join("src/amd/compiler/libaco.a"))?,
        "runs_per_case": 2,
        "waves": waves,
    });
    let receipt_path = output.join("phoenix2-execution.json");
    fs::write(
        &receipt_path,
        serde_json::to_string_pretty(&receipt)? + "\n",
    )?;
    println!(
        "Phoenix2 simulated execution receipt: {}",
        receipt_path.display()
    );
    Ok(())
}

fn observed(stdout: &str, outcome: &str) -> Result<Value> {
    fn line<'a>(stdout: &'a str, prefix: &str) -> Result<&'a str> {
        let mut matches = stdout.lines().filter_map(|line| line.strip_prefix(prefix));
        let value = matches
            .next()
            .with_context(|| format!("missing {prefix} evidence"))?;
        ensure!(matches.next().is_none(), "duplicate {prefix} evidence");
        Ok(value)
    }
    use sha2::{Digest, Sha256};
    ensure!(line(stdout, "OUTCOME ")? == outcome, "unexpected outcome");
    let code = decode_hex(line(stdout, "ISA ")?)?;
    ensure!(
        !code.is_empty() && code.len() % 4 == 0,
        "invalid instruction extent"
    );
    let output = if outcome == "qualified" {
        let bytes = decode_hex(line(stdout, "READBACK ")?)?;
        // This reference is the source-level contract. It never reads NIR, ACO
        // output, a capture from an earlier run, or any shim result.
        let expected: Vec<u8> = (0..64u32)
            .flat_map(|i| ((0x80ff0100 + i * 0x10101) ^ i).to_le_bytes())
            .collect();
        ensure!(bytes == expected, "readback differs from reference");
        let digest = format!("{:x}", Sha256::digest(&bytes));
        ensure!(
            digest == "92910949e6c1ec433e00e85dd19db281474f4c1f3f85288c3afe51a32dd2d287",
            "reference digest changed"
        );
        Some(digest)
    } else {
        ensure!(
            !stdout.lines().any(|line| line.starts_with("READBACK ")),
            "refused case exposed readback"
        );
        None
    };
    Ok(json!({
        "outcome": outcome,
        "resources": line(stdout, "RESOURCES ")?,
        "shader": line(stdout, "SHADER ")?,
        "shader_sha256": format!("{:x}", Sha256::digest(&code)),
        "output_sha256": output,
    }))
}

fn decode_hex(value: &str) -> Result<Vec<u8>> {
    ensure!(
        value.is_ascii() && value.len() % 2 == 0,
        "invalid hex extent"
    );
    (0..value.len())
        .step_by(2)
        .map(|offset| Ok(u8::from_str_radix(&value[offset..offset + 2], 16)?))
        .collect()
}
