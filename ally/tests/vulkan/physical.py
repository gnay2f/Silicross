# SPDX-License-Identifier: GPL-2.0-or-later
"""Read-only host preflight and watchdog for a separately authorized RADV run."""
import os
from pathlib import Path
import re
import signal
import stat
import subprocess
import time

from qualify import RADV, ROOT, WATCHDOG, Refusal, capture, case, require, save, verified_inputs

THERMAL_LIMIT_MILLIC = 80_000
MIN_MEMORY_KIB = 512 * 1024
GPU_IDLE_LIMIT = 20
KERNEL_FAULT = (
    r"amdgpu.*(ring.*timeout|GPU reset|job timed out|VM fault|page fault|GPU fault|GPU recovery|"
    r"failed to resume|GPU scheduler.*(error|failed))|"
    r"(AMD-Vi|IOMMU).*(IO_PAGE_FAULT|event logged.*fault)"
)


def value(path):
    return path.read_text().strip()


def platform_target(sysfs=Path("/sys"), procfs=Path("/proc"), devfs=Path("/dev"),
                    os_release=Path("/etc/os-release")):
    require(re.search(r'^ID="?fedora"?$', value(os_release), re.M), "fedora-required")
    dmi = sysfs / "class/dmi/id"
    require(value(dmi / "sys_vendor") == "ASUSTeK COMPUTER INC." and
            value(dmi / "product_name") in {"ROG Ally RC71L", "ROG Ally RC71L_RC71L"}, "rc71l-required")
    cpus = set(re.findall(r"^model name\s*:\s*(.+)$", value(procfs / "cpuinfo"), re.M))
    require(len(cpus) == 1 and re.fullmatch(r"AMD Ryzen Z1(?: w/ Radeon(?: 740M)? Graphics)?", next(iter(cpus))),
            "ryzen-z1-non-extreme-required")
    candidates = []
    for entry in sorted((sysfs / "class/drm").glob("renderD*")):
        if not re.fullmatch(r"renderD[0-9]+", entry.name):
            continue
        pci = (entry / "device").resolve()
        if (value(pci / "vendor"), value(pci / "device"), value(pci / "subsystem_vendor")) != (
                "0x1002", "0x15c8", "0x1043"):
            continue
        if (pci / "driver").resolve().name == "amdgpu" and pci.is_relative_to(sysfs / "devices"):
            candidates.append((devfs / "dri" / entry.name, pci))
    require(len(candidates) == 1, "one-asus-phoenix2-amdgpu-render-node-required")
    node, pci = candidates[0]
    require(stat.S_ISCHR(node.lstat().st_mode) and os.access(node, os.R_OK | os.W_OK),
            "ordinary-render-node-access-required")
    return node, pci


def sensors(paths, name):
    found = []
    for path in paths:
        if value(path / "name") == name:
            found.extend(sorted(path.glob("temp[0-9]*_input")))
    require(found, "required-thermal-sensor-missing")
    return found


def journal(*args):
    # Use existing ordinary read permissions. Never elevate or reconfigure it.
    return subprocess.run(
        ["/usr/bin/journalctl", "-k", "-b", "--quiet", "--no-pager", "-o", "cat", *args],
        capture_output=True, text=True, timeout=1.0, env={"PATH": "/usr/bin", "LC_ALL": "C"},
    )


class Health:
    def __init__(self, pci):
        self.cpu = sensors(Path("/sys/class/hwmon").glob("hwmon*"), "k10temp")
        self.gpu = sensors((pci / "hwmon").glob("hwmon*"), "amdgpu")
        self.pci = pci
        self.started = int(time.time())
        self.metrics = {
            "samples": 0, "cpu_peak_millicelsius": 0, "gpu_peak_millicelsius": 0,
            "minimum_mem_available_kib": None, "kernel_faults_observed": 0,
        }
        accessible = journal("-n", "1")
        require(accessible.returncode == 0 and accessible.stdout.strip(), "readable-kernel-journal-required")

    def sample(self, preflight=False):
        cpu = max(int(value(path)) for path in self.cpu)
        gpu = max(int(value(path)) for path in self.gpu)
        match = re.search(r"^MemAvailable:\s+(\d+) kB$", value(Path("/proc/meminfo")), re.M)
        require(match, "memory-health-data-unavailable")
        available = int(match[1])
        previous_memory = self.metrics["minimum_mem_available_kib"]
        self.metrics.update(
            samples=self.metrics["samples"] + 1,
            cpu_peak_millicelsius=max(self.metrics["cpu_peak_millicelsius"], cpu),
            gpu_peak_millicelsius=max(self.metrics["gpu_peak_millicelsius"], gpu),
            minimum_mem_available_kib=min(previous_memory, available) if previous_memory is not None else available,
        )
        require(0 < cpu < THERMAL_LIMIT_MILLIC and 0 < gpu < THERMAL_LIMIT_MILLIC, "thermal-preflight-or-monitor-refusal")
        require(available >= MIN_MEMORY_KIB, "insufficient-available-memory")
        if preflight:
            busy = int(value(self.pci / "gpu_busy_percent"))
            require(0 <= busy <= GPU_IDLE_LIMIT, "gpu-not-idle-at-preflight")
        since = self.started - 120 if preflight else self.started
        faults = journal("--since", f"@{since}", "--grep", KERNEL_FAULT, "--case-sensitive=no", "-n", "1")
        require(faults.returncode in (0, 1) and not faults.stderr.strip(), "kernel-health-journal-unavailable")
        if faults.stdout.strip():
            self.metrics["kernel_faults_observed"] = 1
            raise Refusal("kernel-graphics-or-iommu-fault-observed")


def interrupted(_signal, _frame):
    raise Refusal("watchdog-or-interrupt")


def physical(args):
    revision = capture(["git", "rev-parse", "HEAD"], cwd=ROOT)
    require(bool(re.fullmatch(r"[0-9a-f]{40}", args.authorize)) and args.authorize == revision,
            "separate-authorization-for-exact-source-commit-required")
    require(not capture(["git", "status", "--porcelain", "--ignore-submodules=all"], cwd=ROOT),
            "clean-source-checkout-required")
    require(not args.receipt.exists(), "receipt-already-exists")
    deadline = time.monotonic() + WATCHDOG
    result = {"schema": 1, "lane": "Fedora AMDGPU/RADV", "source_commit": revision,
              "profile": "ASUS RC71L Ryzen Z1 non-Extreme Radeon 740M", "outcome": "refused"}
    health = None
    handlers = {sig: signal.signal(sig, interrupted) for sig in (signal.SIGALRM, signal.SIGINT, signal.SIGTERM)}
    signal.setitimer(signal.ITIMER_REAL, WATCHDOG)
    try:
        manifest = Path(RADV)
        layer, result["build"] = verified_inputs(args, manifest, "libvulkan_radeon.so")
        target = platform_target()
        health = Health(target[1])
        health.sample(preflight=True)
        caps, probe = case(args, layer, manifest, "probe", 0, deadline, target, health.sample)
        result.update(capabilities=caps, probe=probe)
        runs = []
        for size in (32, 64):
            if size not in caps["supported_required_sizes_for_workload"]:
                runs.append({"requested_subgroup_size": size, "outcome": "unsupported"})
                continue
            health.sample()
            observed, evidence = case(args, layer, manifest, "run", size, deadline, target, health.sample)
            require(observed == caps, "physical-capabilities-changed")
            runs.append(evidence)
        health.sample()
        result["runs"] = runs
        if all(run["outcome"] == "qualified" for run in runs):
            result["outcome"] = "qualified"
        elif any(run["outcome"] == "qualified" for run in runs):
            result["outcome"] = "partially-qualified"
        else:
            result["outcome"] = "unsupported"
    except (Refusal, OSError, ValueError, KeyError, subprocess.SubprocessError) as exc:
        reason = str(exc) if isinstance(exc, Refusal) else type(exc).__name__
        result["reason"] = reason
        raise Refusal(reason) from None
    finally:
        signal.setitimer(signal.ITIMER_REAL, 0)
        for sig, old in handlers.items():
            signal.signal(sig, old)
        if health:
            result["health"] = health.metrics
        save(args.receipt, result)
