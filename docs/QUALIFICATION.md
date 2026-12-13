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
