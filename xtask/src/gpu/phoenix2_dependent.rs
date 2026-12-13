//! Evidence gate for the dependent GFX1103 hosted workload.
use super::{
    phoenix2::{decode_hex, isolated, line},
    radv_identity::{RadvBuildIdentity, file_sha256, program},
    support::{capture, gpu},
};
use anyhow::{Context, Result, ensure};
use serde_json::{Value, json};
use sha2::{Digest, Sha256};
use std::{ffi::OsStr, fs, path::Path, process::Command};

const SOURCE_PINS: [(&str, &str, &str); 2] = [
    (
        "phoenix2-execute",
        "21a357ae3492df29a2d3dfce4186db3f40414e24bef8b07c48e4728c21cfd6c5",
        "6a6fb5b9f7d595a450ed824376dcd6e59a3a3251760a8bac10fd7ac633df6df4",
    ),
    (
        "phoenix2-consume",
        "89bf04892ede19560a6d017d20b81e00f5af2a7ac8a31816c4829231bec83055",
        "38f1fc23141bb298938b15ec09428518917cb87be7abf647586e5d2ad103691b",
    ),
];
const EXPECTED_OUTPUTS: [[&str; 2]; 2] = [
    [
        "92910949e6c1ec433e00e85dd19db281474f4c1f3f85288c3afe51a32dd2d287",
        "9317f3d9f94918218e48b980f8c4d4ddda163eab3cdf885677b5996d63b31cec",
    ],
    [
        "60a0563b99e828821b2f2df4a08395646c1a6966c5147641615b552e2e6de0c3",
        "e49db82f01d6feca8e7106ffcce7d055fc5ea31a6d73ca593c3c2a05dca0bd8b",
    ],
];
const PRODUCER: [&str; 2] = [
    "d89a1640a8f7cd605d606592a68ad7dd21b9a93b3e767f09c8df8097ba5722d8",
    "984ff6e968b8707f0e7d6d047f8c66b1680d0e377bd34bc2476f6dd5019dd608",
];
const CONSUMER: &str = "dc0e86eaf2d540d255fde406b679d017763f32389d6f75044a9f49ba69d773f0";

struct Case {
    name: &'static str,
    outcome: &'static str,
    jobs: [u32; 3],
}

const fn case(name: &'static str, outcome: &'static str, jobs: [u32; 3]) -> Case {
    Case {
        name,
        outcome,
        jobs,
    }
}

const REFUSED: &str = "submission-refused";
const CASES: [Case; 15] = [
    case("none", "readbacks-observed", [4, 4, 0]),
    case("missing", REFUSED, [2, 1, 0]),
    case("early", REFUSED, [2, 0, 1]),
    case("reject-b", REFUSED, [2, 1, 0]),
    case("cancel-b", "completion-canceled", [2, 1, 1]),
    case("premature", "premature-readback-refused", [2, 1, 1]),
    case("bad-sync", REFUSED, [2, 1, 0]),
    case("overlap", REFUSED, [2, 1, 0]),
    case("destroy", "destruction-refused", [2, 1, 1]),
    case("foreign-buffer", REFUSED, [3, 2, 0]),
    case("foreign-sync", REFUSED, [3, 2, 0]),
    case("no-barrier", "visibility-refused", [2, 2, 0]),
    case("stale", "mutation-observed", [2, 2, 0]),
    case("partial", "mutation-observed", [2, 2, 0]),
    case("wrong", "mutation-observed", [2, 2, 0]),
];

pub(super) fn qualify(
    output: &Path,
    fixture: &Path,
    shim: &Path,
    llvm: &Path,
    build_id: &str,
    identity: &RadvBuildIdentity,
) -> Result<()> {
    let root = crate::tools::root();
    let assembler = program(OsStr::new("llvm-as"))?;
    let version = capture(Command::new(&assembler).arg("--version"))?;
    let version = version
        .lines()
        .find(|line| line.contains("LLVM version"))
        .context("llvm-as did not identify its version")?
        .trim();
    ensure!(
        version == "LLVM version 23.1.6",
        "unqualified assembler {version}"
    );
    let mut inputs = Vec::new();
    let mut bitcodes = Vec::new();
    for (name, source_pin, bitcode_pin) in SOURCE_PINS {
        let source = root.join(format!("ally/tests/{name}.ll"));
        let bitcode = output.join(format!("{name}.bc"));
        ensure!(
            file_sha256(&source)? == source_pin,
            "{name} source pin changed"
        );
        crate::tools::exec(
            Command::new(&assembler)
                .arg(&source)
                .arg("-o")
                .arg(&bitcode),
        )?;
        ensure!(
            file_sha256(&bitcode)? == bitcode_pin,
            "{name} bitcode pin changed"
        );
        inputs.push(
            json!({"workload": name, "source_sha256": source_pin, "bitcode_sha256": bitcode_pin}),
        );
        bitcodes.push(bitcode);
    }
    let mut waves = Vec::new();
    for (wave_id, wave) in ["32", "64"].into_iter().enumerate() {
        let mut cases = Vec::new();
        for case in &CASES {
            let mut evidence = None;
            for attempt in 1..=2 {
                let run = isolated(shim)
                    .arg(fixture)
                    .args(["phoenix2", "dependent", wave, case.name])
                    .args(&bitcodes)
                    .env("AMDGPU_GPU_ID", "phoenix2")
                    .output()?;
                let stdout = std::str::from_utf8(&run.stdout)?;
                let stderr = String::from_utf8_lossy(&run.stderr);
                fs::write(
                    output.join(format!("dependent-wave{wave}-{}-{attempt}.log", case.name)),
                    format!("{stdout}{stderr}"),
                )?;
                ensure!(
                    run.status.success(),
                    "wave{wave} {}: {}\n{stderr}\n{stdout}",
                    case.name,
                    run.status
                );
                let observed = observe(stdout, case, wave, wave_id)
                    .with_context(|| format!("wave{wave} {}", case.name))?;
                ensure!(
                    evidence.as_ref().is_none_or(|first| *first == observed),
                    "wave{wave} {} failed to reproduce",
                    case.name
                );
                evidence = Some(observed);
            }
            cases.push(evidence.context("case lacked evidence")?);
        }
        waves.push(json!({"wave": wave, "cases": cases}));
    }
    let revision = capture(
        Command::new("git")
            .current_dir(root)
            .args(["rev-parse", "HEAD"]),
    )?;
    let status = capture(Command::new("git").current_dir(root).args([
        "status",
        "--porcelain",
        "--ignore-submodules=all",
    ]))?;
    let fixture_sources = [
        "phoenix2_dependent.c",
        "phoenix2_execute.c",
        "phoenix2_execute.h",
        "phoenix2_isa.c",
        "phoenix2_model.c",
        "phoenix2_model.h",
        "phoenix2_shim.c",
        "radv_device.c",
    ]
    .into_iter()
    .map(|file| Ok((file, file_sha256(&gpu().join("amd/tests").join(file))?)))
    .collect::<Result<std::collections::BTreeMap<_, _>>>()?;
    let receipt = json!({
        "schema": 1,
        "execution": "hosted CPU interpretation of two dependent GFX1103 compute workloads",
        "source_commit": revision.trim(),
        "source_clean": status.is_empty(),
        "fixture_sources_sha256": fixture_sources,
        "inputs": inputs,
        "llvm_as_version": version,
        "llvm_as_sha256": file_sha256(&assembler)?,
        "llvm_shared_sha256": file_sha256(llvm)?,
        "radv_build_id": build_id,
        "identity": identity,
        "runs_per_case": 2,
        "waves": waves,
    });
    let path = output.join("phoenix2-dependent.json");
    fs::write(&path, serde_json::to_string_pretty(&receipt)? + "\n")?;
    println!("Phoenix2 dependent execution receipt: {}", path.display());
    Ok(())
}

fn digest(bytes: &[u8]) -> String {
    format!("{:x}", Sha256::digest(bytes))
}

/// Calculate the source-level reference independently of the fixture, PM4, and
/// interpreter. A mutation must alter A and propagate through the actual B output.
fn reference(batch: usize, mutation: &str) -> [Vec<u8>; 2] {
    let seed = if batch == 0 { 0x80ff0100 } else { 0x314289b0 };
    let words = (0..64u32).map(|lane| {
        let initial = seed + lane * 0x10101;
        match mutation {
            "stale" => initial,
            "partial" if lane == 63 => initial,
            "wrong" if lane == 0 => initial ^ 1,
            _ => initial ^ lane,
        }
    });
    [
        words.clone().flat_map(u32::to_le_bytes).collect(),
        words.flat_map(|word| (word ^ 85).to_le_bytes()).collect(),
    ]
}

fn resource_counts(stdout: &str, jobs: [u32; 3]) -> Result<Value> {
    let mut fields = line(stdout, "RESOURCES ")?.split_whitespace();
    let mut totals = Vec::new();
    for resource in ["bo=", "va=", "cpu=", "sync="] {
        let (opened, closed) = fields
            .next()
            .and_then(|field| field.strip_prefix(resource))
            .and_then(|count| count.split_once('/'))
            .context("missing resource balance")?;
        let opened = opened.parse::<u32>()?;
        ensure!(
            opened > 0 && opened == closed.parse::<u32>()?,
            "resource leak"
        );
        totals.push(opened);
    }
    for (prefix, expected) in ["submissions=", "completed=", "canceled="]
        .into_iter()
        .zip(jobs)
    {
        let count = fields
            .next()
            .and_then(|field| field.strip_prefix(prefix))
            .context("missing job count")?;
        ensure!(
            count.parse::<u32>()? == expected,
            "unexpected {prefix}{count}"
        );
    }
    ensure!(fields.next().is_none(), "unexpected ledger entries");
    Ok(json!({
        "bo": totals[0], "va_mappings": totals[1], "cpu_mappings": totals[2], "sync_objects": totals[3],
        "submissions": jobs[0], "completed": jobs[1], "canceled": jobs[2],
    }))
}

fn observe(stdout: &str, case: &Case, wave: &str, wave_id: usize) -> Result<Value> {
    ensure!(
        line(stdout, "OUTCOME ")? == case.outcome,
        "unexpected outcome"
    );
    let metadata = [line(stdout, "SHADER_A ")?, line(stdout, "SHADER_B ")?];
    let shaders = [
        decode_hex(line(stdout, "ISA_A ")?)?,
        decode_hex(line(stdout, "ISA_B ")?)?,
    ];
    for ((metadata, code), sha) in metadata
        .iter()
        .zip(shaders.iter())
        .zip([PRODUCER[wave_id], CONSUMER])
    {
        let vgprs = if wave == "32" { 16 } else { 8 };
        ensure!(
            *metadata
                == format!(
                    "wave={wave} workgroup=64 sgprs=108 vgprs={vgprs} bytes={}",
                    code.len()
                ),
            "unexpected shader execution metadata"
        );
        ensure!(digest(code) == sha, "shader machine code differs from pin");
    }
    let positive = case.name == "none";
    let mutation = case.outcome == "mutation-observed";
    let receipt_markers = stdout
        .lines()
        .filter(|line| {
            ["INTERMEDIATE", "FINAL", "MUTATED_"]
                .iter()
                .any(|prefix| line.starts_with(prefix))
        })
        .count();
    ensure!(
        receipt_markers
            == if positive {
                4
            } else if mutation {
                2
            } else {
                0
            },
        "unexpected readback evidence"
    );
    let mut readbacks = Vec::new();
    if positive {
        for (batch, pins) in EXPECTED_OUTPUTS.iter().enumerate() {
            let expected = reference(batch, "");
            for (index, label) in ["INTERMEDIATE", "FINAL"].into_iter().enumerate() {
                let actual = decode_hex(line(stdout, &format!("{label}{batch} "))?)?;
                ensure!(
                    actual == expected[index] && digest(&actual) == pins[index],
                    "{label}{batch} mismatch"
                );
            }
            readbacks.push(
                json!({"batch": batch, "intermediate_sha256": pins[0], "final_sha256": pins[1]}),
            );
        }
    } else if mutation {
        let expected = reference(0, case.name);
        let qualified = reference(0, "");
        let intermediate = decode_hex(line(stdout, "MUTATED_A ")?)?;
        let final_bytes = decode_hex(line(stdout, "MUTATED_B ")?)?;
        ensure!(
            intermediate == expected[0] && final_bytes == expected[1],
            "B failed to consume the mutated A backing"
        );
        ensure!(
            intermediate != qualified[0] && final_bytes != qualified[1],
            "mutation escaped qualification"
        );
        readbacks.push(json!({"rejected_intermediate_sha256": digest(&intermediate), "rejected_final_sha256": digest(&final_bytes)}));
    }
    Ok(json!({
        "scenario": case.name,
        "outcome": if positive { "qualified" } else if mutation { "mutation-detected" } else { case.outcome },
        "registered_resources_retired": resource_counts(stdout, case.jobs)?,
        "producer_sha256": PRODUCER[wave_id],
        "consumer_sha256": CONSUMER,
        "producer_metadata": metadata[0],
        "consumer_metadata": metadata[1],
        "readbacks": readbacks,
    }))
}
