#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build pinned SPIR-V and run the independent software or opt-in physical lane."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
TOOLS = {
    "bin/glslang": "f9ae14611e0cb34f17984ae4d81286d97711ac50d9fe5aea8644b1ec0e5ce535",
    "bin/spirv-val": "e81d5007dc454d0c41b1dcbde459252ebbeb98a9e300de9c8244c1a63aa61391",
    "lib64/libSPIRV-Tools.so": "e67e3467037b016480df950a41fbf83ee134c10b8ed990759c27e3b4cdc8300b",
    "lib64/libSPIRV-Tools-opt.so": "ea6ee01ddada4ecf43df10532cc002275af8e5ed3b674b330cc29fdf9a357d40",
    "share/vulkan/explicit_layer.d/VkLayer_khronos_validation.json":
        "6ba37faf671325ef83d0c5f8c38d41bdb09ea3592b7b1f7ec4311c75e4d05d8a",
    "lib64/libVkLayer_khronos_validation.so": "8c4a9e9011360a33d7f70a167e12023195a8a3f67d6ca5accea652157e95cc0a",
}
LAYER = "VkLayer_khronos_validation.json"
PINS = {
    "produce": ("91be1bdadbb85c41a2181008894b61383b61d81e16238af8aa33ec5c6c84842f",
                "a0232d7d85342f43d9a6325ed5fae820daf6afe1ec3600ff1a80b908cb0e4b21"),
    "consume": ("faed902e07be48cc7f4ab7ff340cba3c892bd8aedd8585bbac4cb868e3df36d9",
                "54e680aa5958ee9a206ec63a210a07756bc1fd4bfdf05ac2fc10dc6629159fec"),
}
EXPECTED = (
    ("92910949e6c1ec433e00e85dd19db281474f4c1f3f85288c3afe51a32dd2d287",
     "9317f3d9f94918218e48b980f8c4d4ddda163eab3cdf885677b5996d63b31cec"),
    ("60a0563b99e828821b2f2df4a08395646c1a6966c5147641615b552e2e6de0c3",
     "e49db82f01d6feca8e7106ffcce7d055fc5ea31a6d73ca593c3c2a05dca0bd8b"),
)
GPU_BUDGET = 8 * 1024 * 1024
WATCHDOG = 30
LAVAPIPE = "/usr/share/vulkan/icd.d/lvp_icd.x86_64.json"
RADV = "/usr/share/vulkan/icd.d/radeon_icd.x86_64.json"


class Refusal(Exception):
    """A fixed diagnostic suitable for the public receipt."""


def require(condition, reason):
    if not condition:
        raise Refusal(reason)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def save(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile("w", dir=path.parent, encoding="utf-8", delete=False) as stream:
        temp = Path(stream.name)
        try:
            json.dump(value, stream, sort_keys=True, indent=2)
            stream.write("\n")
            stream.close()
            temp.replace(path)
        finally:
            temp.unlink(missing_ok=True)


def capture(argv, **kwargs):
    return subprocess.check_output(argv, text=True, timeout=10, **kwargs).strip()


def check_tools(tools):
    for name, expected in TOOLS.items():
        require(sha(tools / name) == expected, "tool-pin-mismatch")
    manifest = tools / "share/vulkan/explicit_layer.d" / LAYER
    layer = json.loads(manifest.read_text())["layer"]
    require(layer["name"] == "VK_LAYER_KHRONOS_validation" and
            layer["library_path"] == "libVkLayer_khronos_validation.so" and
            layer["api_version"] == "1.4.350", "validation-layer-manifest-mismatch")
    return manifest


def build(args):
    require(os.getuid() != 0 and os.geteuid() == os.getuid(), "requires-unprivileged-user")
    check_tools(args.tools)
    args.out.mkdir(parents=True, exist_ok=True)
    env = os.environ | {"LD_LIBRARY_PATH": str(args.tools / "lib64"), "LC_ALL": "C"}
    glsl = args.tools / "bin/glslang"
    val = args.tools / "bin/spirv-val"
    glsl_version = capture([glsl, "--version"], env=env).splitlines()[0]
    spirv_version = capture([val, "--version"], env=env).splitlines()[0]
    require(glsl_version == "Glslang Version: 11:16.3.0" and
            spirv_version.startswith("SPIRV-Tools v2026.2 "), "tool-version-mismatch")
    for stage, (glsl_pin, spirv_pin) in PINS.items():
        source = HERE / f"{stage}.comp"
        result = args.out / f"{stage}.spv"
        require(sha(source) == glsl_pin, "glsl-source-pin-mismatch")
        subprocess.run([glsl, "-V", "--target-env", "vulkan1.3", "-g0", "-o", result, source],
                       env=env, check=True, timeout=30)
        subprocess.run([val, "--target-env", "vulkan1.3", result], env=env, check=True, timeout=30)
        require(sha(result) == spirv_pin, "spirv-pin-mismatch")
    compiler = capture([args.cc, "--version"]).splitlines()[0]
    version = re.search(r"\bclang version ([0-9.]+)", compiler)
    require(version, "clang-required")
    require((ROOT / "third_party/mesa/include/vulkan/vulkan.h").is_file(), "pinned-mesa-headers-missing")
    subprocess.run([args.cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-I", ROOT / "third_party/mesa/include", HERE / "dispatch.c",
                    "-Wl,-l:libvulkan.so.1", "-o", args.out / "dispatch"], check=True, timeout=60)
    result = {
        "runner_source_sha256": sha(HERE / "dispatch.c"), "runner_sha256": sha(args.out / "dispatch"),
        "clang_version": version[1], "compiler_command_sha256": sha(Path(shutil.which(args.cc))), "glslang_version": glsl_version, "spirv_tools_version": spirv_version,
        "validation_layer_version": "1.4.350", "tool_sha256": TOOLS,
        "vulkan_header_sha256": sha(ROOT / "third_party/mesa/include/vulkan/vulkan_core.h"),
        "workloads": {stage: {"glsl_sha256": glsl_pin, "spirv_sha256": spirv_pin}
                      for stage, (glsl_pin, spirv_pin) in PINS.items()},
    }
    save(args.out / "build.json", result)


def verified_inputs(args, manifest, driver_name):
    layer = check_tools(args.tools)
    metadata = json.loads((args.out / "build.json").read_text())
    require(metadata["runner_source_sha256"] == sha(HERE / "dispatch.c") and
            metadata["runner_sha256"] == sha(args.out / "dispatch") and metadata["tool_sha256"] == TOOLS,
            "runner-build-identity-mismatch")
    for stage, (glsl_pin, spirv_pin) in PINS.items():
        require(sha(HERE / f"{stage}.comp") == glsl_pin and sha(args.out / f"{stage}.spv") == spirv_pin,
                "workload-pin-mismatch")
    match = json.loads(manifest.read_text())["ICD"]["library_path"]
    require(match == f"/usr/lib64/{driver_name}", "unexpected-icd-library")
    metadata["driver_manifest_sha256"] = sha(manifest)
    metadata["driver_library_sha256"] = sha(Path(match))
    metadata["loader_sha256"] = sha(Path("/usr/lib64/libvulkan.so.1"))
    return layer, metadata


def command(args, layer, manifest, mode, size, target=None):
    # Fresh filesystem, PID and network namespaces. The only program data
    # bind mounts are the runner, its SPIR-V inputs and its pinned Vulkan tools.
    sandbox = [
        "bwrap", "--unshare-all", "--die-with-parent", "--new-session", "--clearenv",
        "--dir", "/usr", "--ro-bind", "/usr/lib64", "/usr/lib64", "--symlink", "usr/lib64", "/lib64",
        "--ro-bind-try", "/usr/share/libdrm", "/usr/share/libdrm",
        "--dev", "/dev", "--dir", "/sys", "--proc", "/proc", "--tmpfs", "/tmp",
        "--dir", "/work", "--dir", "/work/layers", "--ro-bind", layer, f"/work/layers/{LAYER}",
        "--dir", "/work/lib",
        "--ro-bind", manifest, "/work/icd.json", "--ro-bind", args.out / "dispatch", "/work/dispatch",
        "--ro-bind", args.out / "produce.spv", "/work/produce.spv",
        "--ro-bind", args.out / "consume.spv", "/work/consume.spv",
    ]
    for tool in TOOLS:
        if tool.startswith("lib64/"):
            sandbox += ["--ro-bind", args.tools / tool, "/work/lib/" + Path(tool).name]
    if target:
        node, dev_path = target
        # The loader and libdrm may query the chosen render node's sysfs
        # association. Mount that subtree read-only, with its two class links.
        for alias in (Path("/sys/class/drm") / node.name,
                      Path("/sys/dev/char") / f"{os.major(node.stat().st_rdev)}:{os.minor(node.stat().st_rdev)}"):
            sandbox += ["--symlink", alias.resolve(), alias]
        sandbox += ["--ro-bind", dev_path, dev_path, "--dev-bind", node, node]
    else:
        node = "-"
    sandbox += [
        "--chdir", "/tmp", "--setenv", "VK_DRIVER_FILES", "/work/icd.json",
        "--setenv", "VK_LAYER_PATH", "/work/layers", "--setenv", "LD_LIBRARY_PATH", "/work/lib",
        "--setenv", "HOME", "/tmp", "--setenv", "XDG_RUNTIME_DIR", "/tmp",
        "--setenv", "XDG_CONFIG_HOME", "/tmp", "--setenv", "XDG_DATA_HOME", "/tmp",
        "--setenv", "XDG_CONFIG_DIRS", "/tmp", "--setenv", "XDG_DATA_DIRS", "/tmp",
    ]
    return sandbox + [
        "--", "/work/dispatch", "physical" if target else "software", mode, str(size),
        "/work/produce.spv", "/work/consume.spv", node,
    ]


def invoke(argv, deadline, monitor=None):
    with subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as child:
        try:
            while True:
                remaining = deadline - time.monotonic()
                require(remaining > 0, "watchdog-expired")
                try:
                    stdout, stderr = child.communicate(timeout=min(remaining, 0.25 if monitor else remaining))
                except subprocess.TimeoutExpired:
                    if monitor:
                        monitor()
                    continue
                if monitor:
                    monitor()
                return child.returncode, stdout, stderr
        finally:
            if child.poll() is None:
                child.kill()
                child.communicate()


def fields(stdout, prefix, count):
    matches = [line.removeprefix(prefix + " ").split() for line in stdout.splitlines()
               if line.startswith(prefix + " ")]
    require(len(matches) == 1 and len(matches[0]) == count, f"invalid-{prefix.lower()}-evidence")
    return matches[0]


def capabilities(stdout):
    driver, version, release = map(int, fields(stdout, "DRIVER", 3))
    normal, low, high, max_groups, required = map(int, fields(stdout, "CAPABILITIES", 5))
    sizes = [n for n in (1, 2, 4, 8, 16, 32, 64)
             if required and low <= n <= high and 64 // n <= max_groups]
    return {
        "driver_id": driver, "driver_version": f"{release >> 22}.{release >> 12 & 1023}.{release & 4095}",
        "vulkan_api": f"{version >> 22 & 127}.{version >> 12 & 1023}.{version & 4095}",
        "default_subgroup_size": normal, "min_subgroup_size": low, "max_subgroup_size": high,
        "max_compute_workgroup_subgroups": max_groups,
        "supported_required_sizes_for_workload": sizes,
        "unsupported_target_sizes": [n for n in (32, 64) if n not in sizes],
        "workgroup_invocations": 64,
    }


def reference(chain, mask):
    seed = (0x80FF0100, 0x314289B0)[chain]
    words = [((seed + i * 0x10101) ^ i) for i in range(64)]
    return [b"".join(struct.pack("<I", value ^ m) for value in words) for m in (0, mask)]


def observe(stdout, mode, requested, caps):
    want = 1 if mode == "validation" else 0
    warnings, errors, hazards = map(int, fields(stdout, "VALIDATION", 3))
    require((warnings, errors, hazards) == (0, want, want), "unexpected-validation-results")
    resources = {}
    for name, balance in zip(("buffers", "allocations", "mappings", "timeline_semaphores", "fences"),
                             fields(stdout, "RESOURCES", 5)):
        created, retired = map(int, balance.split("/"))
        require(created == retired, "unbalanced-resource-ledger")
        resources[name] = retired
    result = {"mode": mode, "requested_subgroup_size": requested or None, "resources_retired": resources,
              "validation": {"warnings": warnings, "errors": errors, "sync_hazards": hazards}}
    outputs = [line.split() for line in stdout.splitlines() if line.startswith("OUTPUT ")]
    if mode in ("probe", "validation"):
        require(not outputs and "EXECUTED " not in stdout, "unexpected-compute-execution")
        return result
    effective, fences, allocated = map(int, fields(stdout, "EXECUTED", 3))
    require(effective == (requested or caps["default_subgroup_size"]) and fences == 4 and
            0 < allocated <= GPU_BUDGET and tuple(resources.values()) == (8, 8, 8, 2, 4), "invalid-execution-evidence")
    require(len(outputs) == 4 and all(len(row) == 4 for row in outputs), "missing-readback")
    evidence = []
    for chain in range(2):
        qualified = reference(chain, 85)
        act = []
        for stage in range(2):
            _, c, s, content = outputs[chain * 2 + stage]
            require((int(c), int(s)) == (chain, stage) and len(content) == 512, "invalid-readback")
            act.append(bytes.fromhex(content))
        digests = [hashlib.sha256(data).hexdigest() for data in act]
        matches_reference = act == qualified and tuple(digests) == EXPECTED[chain]
        if mode == "mutation":
            require(not matches_reference and act == reference(chain, 84) and act[0] == qualified[0],
                    "output-mutation-escaped-byte-comparison")
        else:
            require(matches_reference, "phase2b-byte-or-digest-mismatch")
        evidence.append({"intermediate_sha256": digests[0], "final_sha256": digests[1]})
    result.update(effective_subgroup_size=effective, completed_fences=fences, allocation_bytes=allocated,
                  boundary_canaries="pass", readbacks=evidence,
                  outcome="incorrect-output-detected" if mode == "mutation" else "qualified")
    return result


def case(args, layer, manifest, mode, size, deadline, target=None, monitor=None):
    code, stdout, stderr = invoke(command(args, layer, manifest, mode, size, target), deadline, monitor)
    if target:
        # Exclude backend diagnostic text from physical receipts.
        if "ABORT queue-ownership-unresolved" in stdout:
            raise Refusal("queue-ownership-unresolved")
        require(code == 0, "physical-vulkan-refusal")
    elif code != 0:
        print(stderr, file=sys.stderr, end="")
        raise Refusal("isolated-software-vulkan-refusal")
    caps = capabilities(stdout)
    return caps, observe(stdout, mode, size, caps)


def software(args):
    manifest = Path(LAVAPIPE)
    layer, metadata = verified_inputs(args, manifest, "libvulkan_lvp.so")
    caps, probe = case(args, layer, manifest, "probe", 0, time.monotonic() + WATCHDOG)
    require(caps["driver_id"] == 13, "unexpected-software-device")
    runs = [probe]
    for mode, size in [("validation", 0), ("mutation", 0), ("run", 0)] + [
            ("run", size) for size in caps["supported_required_sizes_for_workload"]]:
        observed = []
        for _ in range(2):
            observed_caps, evidence = case(args, layer, manifest, mode, size, time.monotonic() + WATCHDOG)
            require(observed_caps == caps, "software-capabilities-changed")
            observed.append(evidence)
        require(observed[0] == observed[1], "isolated-reproduction-mismatch")
        runs.append(observed[0])
    identity = capture(["git", "rev-parse", "HEAD"], cwd=ROOT)
    clean = not capture(["git", "status", "--porcelain", "--ignore-submodules=all"], cwd=ROOT)
    save(args.receipt, {
        "schema": 1, "lane": "Mesa Lavapipe software Vulkan", "source_commit": identity, "source_clean": clean,
        "build": metadata, "capabilities": caps, "runs": runs, "repetitions_per_case": 2,
    })


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    for action in ("build", "software", "physical"):
        child = commands.add_parser(action)
        child.add_argument("--tools", type=Path, required=True, help="isolated Fedora tool prefix ending in usr")
        child.add_argument("--out", type=Path, required=True)
        if action == "build":
            child.add_argument("--cc", default="clang")
        else:
            child.add_argument("--receipt", type=Path, required=True)
        if action == "physical":
            child.add_argument("--authorize", required=True, help="exact separately approved clean source commit")
    args = parser.parse_args()
    require(os.getuid() != 0 and os.geteuid() == os.getuid(), "requires-unprivileged-user")
    args.tools, args.out = args.tools.resolve(), args.out.resolve()
    if args.action == "physical":
        from physical import physical
        physical(args)
    elif args.action == "software":
        software(args)
    else:
        build(args)


if __name__ == "__main__":
    # The physical module shares the same launcher helpers and refusal type.
    sys.modules["qualify"] = sys.modules[__name__]
    try:
        main()
    except (Refusal, OSError, ValueError, KeyError, subprocess.SubprocessError) as exc:
        reason = str(exc) if isinstance(exc, Refusal) else type(exc).__name__
        sys.exit(f"Qualification refused: {reason}")
