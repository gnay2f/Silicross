# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-independent checks for evidence parsing and physical admission."""
from pathlib import Path
from tempfile import TemporaryDirectory
import subprocess
import time
import unittest
from types import SimpleNamespace
from unittest.mock import patch

from physical import Health, physical, platform_target
from qualify import Refusal, capabilities, invoke, observe, reference


class EvidenceTests(unittest.TestCase):
    def setUp(self):
        self.hardware = "DRIVER 13 4211042 109060104\nCAPABILITIES 8 8 8 32 1\n"
        self.caps = capabilities(self.hardware)

    def output(self, mask=85):
        readbacks = "".join(
            f"OUTPUT {chain} {stage} {data.hex()}\n"
            for chain in range(2) for stage, data in enumerate(reference(chain, mask)))
        return (self.hardware + readbacks + "EXECUTED 8 4 2304\n"
                "RESOURCES 8/8 8/8 8/8 2/2 4/4\nVALIDATION 0 0 0\n")

    def test_subgroup_size_comes_from_capabilities_and_shader_proofs(self):
        self.assertEqual(self.caps["supported_required_sizes_for_workload"], [8])
        self.assertEqual(self.caps["unsupported_target_sizes"], [32, 64])
        self.assertEqual(observe(self.output(), "run", 8, self.caps)["effective_subgroup_size"], 8)
        with self.assertRaisesRegex(Refusal, "invalid-execution-evidence"):
            observe(self.output(), "run", 64, self.caps)

    def test_mutation_fails_the_positive_gate(self):
        mutated = self.output(84)
        with self.assertRaisesRegex(Refusal, "phase2b-byte-or-digest-mismatch"):
            observe(mutated, "run", 8, self.caps)
        self.assertEqual(observe(mutated, "mutation", 8, self.caps)["outcome"], "incorrect-output-detected")
        with self.assertRaisesRegex(Refusal, "output-mutation-escaped-byte-comparison"):
            observe(self.output(), "mutation", 8, self.caps)

    def test_stale_or_incomplete_readback_is_refused(self):
        for before, after in (("8/8", "8/7"), ("EXECUTED 8 4", "EXECUTED 8 3"),
                              ("VALIDATION 0 0 0", "VALIDATION 0 1 0")):
            with self.assertRaises(Refusal):
                observe(self.output().replace(before, after, 1), "run", 8, self.caps)


class PhysicalAdmissionTests(unittest.TestCase):
    def setUp(self):
        temporary = TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.sys = self.root / "sys"
        self.proc = self.root / "proc"
        self.dev = self.root / "dev"
        self.os_release = self.root / "os-release"
        self.device = self.sys / "devices/pci-0000"
        self.driver = self.sys / "drivers/amdgpu"
        self.node = self.dev / "dri/renderD128"
        self.write(self.os_release, "ID=fedora\n")
        self.write(self.sys / "class/dmi/id/sys_vendor", "ASUSTeK COMPUTER INC.\n")
        self.write(self.sys / "class/dmi/id/product_name", "ROG Ally RC71L_RC71L\n")
        self.write(self.proc / "cpuinfo", "model name : AMD Ryzen Z1 w/ Radeon Graphics\n")
        self.write(self.device / "vendor", "0x1002\n")
        self.write(self.device / "device", "0x15c8\n")
        self.write(self.device / "subsystem_vendor", "0x1043\n")
        self.driver.mkdir(parents=True)
        (self.device / "driver").symlink_to(self.driver)
        entry = self.sys / "class/drm/renderD128"
        entry.mkdir(parents=True)
        (entry / "device").symlink_to(self.device)
        self.write(self.node, "")

    @staticmethod
    def write(path, text):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def identify(self):
        return platform_target(self.sys, self.proc, self.dev, self.os_release)

    def test_extreme_profile_never_reaches_render_node_selection(self):
        self.write(self.proc / "cpuinfo", "model name : AMD Ryzen Z1 Extreme\n")
        with self.assertRaisesRegex(Refusal, "ryzen-z1-non-extreme-required"):
            self.identify()

    def test_requires_phoenix2_and_ordinary_character_device(self):
        with self.assertRaisesRegex(Refusal, "ordinary-render-node-access-required"):
            self.identify()
        with patch("physical.stat.S_ISCHR", return_value=True):
            self.assertEqual(self.identify(), (self.node, self.device))
        self.write(self.device / "device", "0x15bf\n")
        with self.assertRaisesRegex(Refusal, "one-asus-phoenix2"):
            self.identify()


class SafetyTests(unittest.TestCase):
    def test_watchdog_refuses_expired_child(self):
        with self.assertRaisesRegex(Refusal, "watchdog-expired"):
            invoke(["/usr/bin/sleep", "10"], time.monotonic() + 0.05)

    def test_authorization_precedes_host_access(self):
        with patch("physical.capture", return_value="a" * 40), patch("physical.platform_target") as probe:
            with self.assertRaisesRegex(Refusal, "separate-authorization"):
                physical(SimpleNamespace(authorize="b" * 40))
            probe.assert_not_called()

    def test_thermal_limit_and_kernel_fault_are_terminal(self):
        sample = Health.__new__(Health)
        sample.started = 0
        sample.pci = Path("/fake")
        sample.cpu, sample.gpu = [Path("/cpu")], [Path("/gpu")]
        sample.metrics = dict(samples=0, cpu_peak_millicelsius=0, gpu_peak_millicelsius=0,
                              minimum_mem_available_kib=None, kernel_faults_observed=0)

        def health_value(path):
            return "MemAvailable: 1048576 kB" if path.name == "meminfo" else "80000"

        with patch("physical.value", side_effect=health_value), patch("physical.journal") as journal:
            with self.assertRaisesRegex(Refusal, "thermal-preflight-or-monitor-refusal"):
                sample.sample()
            journal.assert_not_called()

        kernel_fault = subprocess.CompletedProcess([], 0, stdout="amdgpu fault", stderr="")
        with patch("physical.value", side_effect=lambda p: "MemAvailable: 1048576 kB"
                   if p.name == "meminfo" else "65000"), patch("physical.journal", return_value=kernel_fault):
            with self.assertRaisesRegex(Refusal, "kernel-graphics-or-iommu-fault-observed"):
                sample.sample()
            self.assertEqual(sample.metrics["kernel_faults_observed"], 1)


if __name__ == "__main__":
    unittest.main()
