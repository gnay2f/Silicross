# Hosted qualification and external oracles

The original rebrand verification reported 21 ignored tests in the selected host suite. That count spans six packages. Other configurations, including full-feature hardware-driver builds, expose additional oracles. The [manifest](../xtask/src/oracles/manifest.json) inventories ignored tests, prerequisites and the deliberate manual entry points.

| Tests in the earlier report | Inputs and disposition |
| --- | --- |
| 1 CLI AEA benchmark | A matched restore archive, member and hash inventory. Keep the benchmark opt-in and measure it using locally obtained inputs. |
| 2 CLI firmware provisioning tests | Staged firmware output and a pinned NVIDIA package fixture. Retain the offline synthetic download and refusal tests in normal CI. |
| 4 boot-core topology tests | Firmware-derived CPU topology, pre/post assignment tables and J475D fixtures. Reproduce using privately held redacted or licensed inputs when available. Hosted DMA refusal and topology unit tests remain in CI. |
| 2 loader assigned-device-tree tests | CPU device-tree directories or assigned tables. Keep external data separate and use the synthetic decoding tests by default. |
| 4 loader iBoot and coprocessor tests | iBoot only, or a matching scoped coprocessor fixture directory with the required iBoot input. Retain the synthetic configuration and heap tests. |
| 3 loader device oracles | Loader device-tree directory, a DART fixture or T6000 MCC device tree. Keep capture-backed checks opt-in. |
| 1 loader wireless provisioning test | A firmware-provisioning receipt. Use the normal recipe-selection tests without publishing the input. |
| 1 loader Phoenix2 firmware test | An unpacked locally obtained tree and its AMD license. This check reads and hashes 13 selected members. |
| 1 TLS OpenSSL test | Python 3 with its OpenSSL-backed ssl module and loopback. The test now materializes the public DER fixture identities for Python and runs in Linux CI. |
| 2 xtask build tests | A Clang configuration probe and a retained LLVM/Mesa native archive build. The configuration probe can run with development tools. The native archive test requires matching retained inputs and an explicit checksum. |

List requirements without running the tests:

```sh
cargo xtask oracles --list
```

The Phoenix2 Metal opener is now registered as a manual test. Its dedicated RADV harness supplies the isolated DRM shim and a matching hosted library. Keep that operation separate from physical GPU work. Use the normal hosted CI matrix and the [build guide](BUILD.md#host-checks) for the public qualification baseline.

## Phase 2B hosted workspace inventory

The wider Phase 2A regression skipped 328 registered tests. This is the same hosted profile used to review prerequisites for Phase 2B. The earlier 21-test report used a narrower selection. The manifest links to each test source and describes the input expected by its runner.

| Suite | Skipped | Prerequisites and disposition |
| --- | ---: | --- |
| Host CLI | 3 | One restore archive benchmark and two firmware provisioning fixtures. Keep the work opt-in and keep archives, payloads and local receipts private. |
| Boot core | 4 | Original or prepared CPU topology and assigned device-tree material. Keep hosted synthetic topology and DMA refusal checks in normal testing. |
| Compiler | 19 | Sixteen opt-in timing/census cases, two separately assembled QEMU instruction oracles and one exhaustive half conversion comparison. Keep timing outside pass/fail CI. The instruction checks require compatible tools and QEMU. |
| Network driver | 181 | Reference C/source-derived streams, hardware traces, or pinned firmware images. Source-only oracle generation is appropriate with known build inputs. Private traces and licensed local images stay outside the repository. |
| Guest engine | 29 | Twenty-seven opt-in timing and corpus cases, including one integration test, and two external guest artifact oracles for EL0 and pointer authentication. |
| Loader | 11 | Prepared assigned/device-tree, iBoot and coprocessor inputs or local vendor firmware and provisioning evidence. Run the synthetic parsing and refusal tests by default. |
| SoC | 78 | Six manual diagnostics and 72 reference oracles. The latter primarily require original device trees, firmware or kernel extracts. The signature oracle uses a public fixture and the OpenSSL CLI. |
| TLS | 1 | An OpenSSL-enabled Python runtime and loopback. Linux CI runs this check explicitly. |
| xtask | 2 | Opt-in Clang configuration and retained native archive checks, with matching build inputs and identity for the archive. |
| **Total** | **328** | **51 manual cases and 277 opt-in oracles in the broad hosted run.** |

The [dependent RADV lane](PHOENIX2-DEPENDENT.md) adds a separate hosted qualification receipt. It does not consume external firmware, platform captures or vendor graphics assets.

## Dependency warnings

Both locked graphs contain `crypto-bigint` 0.7.9. RustSec reports zero vulnerabilities for both at database revision `9af89d8dc6de67777f9d58b78106c8add835ea2b`. It still reports yanked `serde`, `serde_core` and `serde_derive` 1.0.229 in both lockfiles and yanked `pin-project-lite` 0.2.17 in the host lockfile. The UEFI graph also reports unmaintained `paste` 1.0.15. Keep the warnings visible. A Serde roll-forward must qualify all three packages together against both locked graphs, and removing `paste` requires replacing or updating the crates that bring it into the UEFI graph.

## Phase 2C follow-up on the 501 skipped tests

The broader Phase 2B workspace run included all 328 earlier skips and 173 additional opt-in oracles. The compiler run used the same tests with test-profile optimization enabled. The table accounts for the additional oracles by test executable. The [per-test manifest](../xtask/src/oracles/manifest.json) records specific paths, tools and environment variables.

| Additional oracles | Count | Prerequisites and disposition |
| --- | ---: | --- |
| Driver integration suite | 73 | Independent controller and peripheral C replay inputs, USB descriptor/traffic fixtures, or local controller firmware with applicable rights. Retain synthetic cases in default CI. |
| Driver base | 23 | Independent source-derived GPIO, SPI, SMBus, SoundWire, EC, Thunderbolt and platform power traces. Keep fixture generation and privileged capture separate. |
| SoC data | 23 | Apple device trees, boot and kernel artifacts, and prepared/original assignment tables. Use private, permitted local inputs. |
| PMGR handoff and M1 PMGR handoff | 27 | Original ADT, iBoot, LLB and kernelcache comparisons for the two handoff fixture families. Analyze locally supplied material without executing its firmware. |
| Storage driver | 14 | Independent MMC and SDHCI reference fixtures. The qtest case also requires a matching QEMU executable and generated output. |
| Runtime | 8 | External TSS runner oracles and prepared original-platform ADT cases. A TSS runner requires its separate input and execution authorization. |
| Audio driver | 5 | Source- or capture-derived ACP/I²S, HDA and SOF reference fixtures. |
| **Additional total** | **173** | **The broad profile accounts for 450 oracles and 51 manual cases.** |

The Phase 2C release retains the two locked dependency graphs. A host dry run resolved `pin-project-lite` 0.2.19. The three Serde 1.0.230 releases require coordinated resolution and testing in both graphs. The optional UEFI Mesa compiler, NAK and NIL crates bring in `paste`; replacement requires validating those generated/native paths.
