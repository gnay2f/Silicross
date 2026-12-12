# Changes from Stela v0.5.0

Stela-AMD modified the files listed below on the given dates. The snapshot is based on Stela commit `cd732c12f6c4d0fdfb5fffba2f68c09f2bbf21fc`; see [provenance](PROVENANCE.md) for original Stela credits, dependency terms and the development source revision.

## Development changes

| Source path | Change | Dates |
| --- | --- | --- |
| `Cargo.lock` | Modified | 2026-12-06 |
| `ally/tests/grid.frag` | Added | 2026-12-05 |
| `ally/tests/grid.vert` | Added | 2026-12-05 |
| `ally/tests/offscreen.c` | Added | 2026-12-05 |
| `ally/tests/pattern.ll` | Added | 2026-12-05 |
| `ally/tests/reference.c` | Added | 2026-12-05 |
| `ally/tests/reference.h` | Added | 2026-12-05 |
| `crates/stela-boot-core/src/dma_handoff.rs` | Added | 2026-12-06 |
| `crates/stela-boot-core/src/dma_handoff/tests.rs` | Added | 2026-12-06 |
| `crates/stela-boot-core/src/firmware_state.rs` | Modified | 2026-12-06 |
| `crates/stela-boot-core/src/firmware_state/legacy_release.rs` | Added | 2026-12-06 |
| `crates/stela-boot-core/src/gpu_display.rs` | Added | 2026-12-05 |
| `crates/stela-boot-core/src/gpu_status.rs` | Modified | 2026-12-05 |
| `crates/stela-boot-core/src/lib.rs` | Modified | 2026-12-05, 2026-12-06 |
| `crates/stela-boot/Cargo.lock` | Modified | 2026-12-06 |
| `crates/stela-boot/Cargo.toml` | Modified | 2026-12-05 |
| `crates/stela-boot/src/boot_exit.rs` | Modified | 2026-12-06 |
| `crates/stela-boot/src/engine/gpu.rs` | Modified | 2026-12-05 |
| `crates/stela-boot/src/engine/gpu/before.rs` | Modified | 2026-12-05 |
| `crates/stela-boot/src/engine/gpu/client.rs` | Modified | 2026-12-05 |
| `crates/stela-boot/src/engine/gpu/display.rs` | Modified | 2026-12-05 |
| `crates/stela-boot/src/firmware.rs` | Modified | 2026-12-06 |
| `crates/stela-boot/src/host_check.rs` | Modified | 2026-12-06 |
| `crates/stela-boot/src/main.rs` | Modified | 2026-12-06 |
| `crates/stela-boot/src/native_dma.rs` | Modified | 2026-12-06 |
| `crates/stela-boot/src/system.rs` | Modified | 2026-12-06 |
| `crates/stela-cli/src/setup/firmware.rs` | Modified | 2026-12-05 |
| `crates/stela-cli/src/setup/tests.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/Cargo.toml` | Modified | 2026-12-05, 2026-12-06 |
| `crates/stela-driver-gpu/build.rs` | Modified | 2026-12-05, 2026-12-06 |
| `crates/stela-driver-gpu/build/amdgpu.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/build/nouveau.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/amd/tests/phoenix2_shim.c` | Added | 2026-12-05 |
| `crates/stela-driver-gpu/src/amd/tests/radv_device.c` | Modified | 2026-12-05, 2026-12-06 |
| `crates/stela-driver-gpu/src/amd/tests/radv_host.c` | Added | 2026-12-05 |
| `crates/stela-driver-gpu/src/amdgpu.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/cold.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/cold/tests.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/compat/linux/stela/amdgpu_fence_test.c` | Added | 2026-12-06 |
| `crates/stela-driver-gpu/src/compat/linux/stela/drm_syncobj_test.c` | Added | 2026-12-06 |
| `crates/stela-driver-gpu/src/compiler/meson.build` | Modified | 2026-12-06 |
| `crates/stela-driver-gpu/src/compiler/tests/air_cpu.c` | Added | 2026-12-06 |
| `crates/stela-driver-gpu/src/compiler/tests/air_cpu.h` | Added | 2026-12-06 |
| `crates/stela-driver-gpu/src/compiler/tests/air_cpu_qualification.c` | Added | 2026-12-06 |
| `crates/stela-driver-gpu/src/lib.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/metal/amd.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/metal/amd/tests.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/metal/command_buffer.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/metal/command_buffer/device_generated.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/metal/command_buffer/render.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/metal/command_buffer/tests.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/metal/device/execution_sets.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/metal/device/pipelines.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/metal/device/queue.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/metal/device/tests.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/metal/kms.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/metal/kms/tests.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/metal/kms/tests/outputs.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/metal/native.rs` | Modified | 2026-12-05, 2026-12-06 |
| `crates/stela-driver-gpu/src/metal/native/tests.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/metal/native/tests/lifecycle.rs` | Modified | 2026-12-06 |
| `crates/stela-driver-gpu/src/metal/open.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/metal/open/phoenix2.rs` | Added | 2026-12-05, 2026-12-06 |
| `crates/stela-driver-gpu/src/metal/pipeline.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/metal/pixel_format/extended_range.rs` | Modified | 2026-12-06 |
| `crates/stela-driver-gpu/src/metal/vulkan/backend.rs` | Modified | 2026-12-05 |
| `crates/stela-driver-gpu/src/stack.rs` | Modified | 2026-12-05 |
| `crates/stela-drivers/Cargo.toml` | Modified | 2026-12-05 |
| `crates/stela-drivers/src/usb/ethernet.rs` | Modified | 2026-12-06 |
| `crates/stela-drivers/src/usb/ethernet/asix/tests.rs` | Modified | 2026-12-06, 2026-12-07 |
| `crates/stela-drivers/src/usb/xhci/quirks.rs` | Modified | 2026-12-06 |
| `crates/stela-linux/src/compat/kernel/device.c` | Modified | 2026-12-05 |
| `crates/stela-linux/src/compat/kernel/irq.c` | Modified | 2026-12-06 |
| `crates/stela-linux/src/compat/stela/workqueue_test.c` | Modified | 2026-12-06 |
| `crates/stela-loader/src/host_firmware/bundle/tests.rs` | Modified | 2026-12-05 |
| `crates/stela-loader/src/host_firmware/recipes.rs` | Modified | 2026-12-05 |
| `crates/stela-mesa/Cargo.toml` | Modified | 2026-12-06 |
| `crates/stela-mesa/build.rs` | Modified | 2026-12-06 |
| `crates/stela-observer/Cargo.lock` | Added | 2026-12-06 |
| `crates/stela-observer/Cargo.toml` | Added | 2026-12-06 |
| `crates/stela-observer/src/main.rs` | Added | 2026-12-06 |
| `crates/stela-runtime/src/platform/net/ranges/tests.rs` | Modified | 2026-12-07 |
| `crates/stela-scout/Cargo.lock` | Added | 2026-12-06 |
| `crates/stela-scout/Cargo.toml` | Added | 2026-12-06 |
| `crates/stela-scout/src/firmware.rs` | Added | 2026-12-06 |
| `crates/stela-scout/src/main.rs` | Added | 2026-12-06 |
| `crates/stela-scout/src/pci.rs` | Added | 2026-12-06 |
| `crates/stela-scout/src/tests.rs` | Added | 2026-12-06 |
| `xtask/src/boot.rs` | Modified | 2026-12-05 |
| `xtask/src/gpu.rs` | Modified | 2026-12-05, 2026-12-06 |
| `xtask/src/gpu/fetch.rs` | Modified | 2026-12-06 |
| `xtask/src/gpu/hosted.rs` | Modified | 2026-12-05 |
| `xtask/src/gpu/nvk.rs` | Modified | 2026-12-05, 2026-12-06 |
| `xtask/src/gpu/radv.rs` | Modified | 2026-12-05, 2026-12-06 |
| `xtask/src/gpu/radv_archive.rs` | Added | 2026-12-06 |
| `xtask/src/gpu/radv_identity.rs` | Added | 2026-12-06 |

## Development source commits

| Date | Original commit | Original author | Summary |
| --- | --- | --- | --- |
| 2026-12-07 | `487118eb3` | Codex | Verify USB carrier recovery and host range retry |
| 2026-12-06 | `aa6d95603` | Codex | Qualify Phoenix2 xHCI and AX88179 USB Ethernet compatibility |
| 2026-12-06 | `28ab8d773` | Codex | Reject unsupported AIR CPU memory conflicts and replay review controls |
| 2026-12-06 | `327cff64f` | Codex | Qualify AIR workgroup ordering and multidimensional IDs |
| 2026-12-06 | `06df543cd` | Codex | Qualify AIR outputs and both Phoenix2 compute wave sizes |
| 2026-12-06 | `c436ac568` | Codex | Add a hosted AIR-derived NIR execution fixture |
| 2026-12-06 | `dd7d95e67` | Codex | Qualify native RADV integration and record reproducible evidence |
| 2026-12-06 | `db3d68079` | Codex | Verify that linked RADV code references the override |
| 2026-12-06 | `b9ca58609` | Codex | Bind effective RADV inputs to native archive admission |
| 2026-12-06 | `772de7444` | Codex | docs(ally): document Navi22 comparison, RADV build-ID, GFX1103 and Zen 4 qualification |
| 2026-12-06 | `71ad18b1a` | Codex | gpu(radv): derive deterministic -Dradv-build-id from pinned build inputs |
| 2026-12-06 | `6552b1563` | Codex | Require verified platform DMA ownership before native firmware exit |
| 2026-12-06 | `bed0ddcc1` | Codex | Add a standalone Secure Boot Scout observer |
| 2026-12-06 | `b5500eb46` | Codex | Fix Scout EFI refusal, memory map and PCI diagnostics |
| 2026-12-06 | `25add9659` | Codex | Add isolated Stela Scout discovery EFI and qualification fixtures |
| 2026-12-06 | `4dbf1fea0` | Codex | Qualify native AMDGPU fence completion and retain uncertain DMA owners |
| 2026-12-05 | `022e23e52` | Codex | Qualify Phoenix2 Metal compatibility and eDP discovery in fixtures |
| 2026-12-05 | `8aa05bd3d` | Codex | Gate experimental Phoenix2 AMDGPU and RADV integration |
| 2026-12-05 | `5dfee2ac1` | Codex | Preserve Ally hardware, release recovery, build and GPU qualification evidence |
| 2026-12-05 | `9b1870f8c` | Codex | Backport Phoenix2 firmware planning and verify its pinned images |

## Snapshot preparation on December 12, 2026

The Stela-AMD publication prepared the public README, project policies, issue forms, build documentation and ignore rules. It omitted the private engineering records, local helper scripts and upstream binary release workflow from the snapshot. It also removed the redundant PEM copies of the synthetic test private keys and their entries in `crates/stela-tls/tests/fixtures/certificate-fixtures.json`. The DER versions used by the loopback suites are still present.

The follow-up applied rustfmt to `crates/stela-drivers/src/usb/xhci/quirks.rs`, `crates/stela-boot/src/engine/gpu/before.rs` and `crates/stela-boot/src/engine/network.rs` on the same date.
It also documented the intentional non-string JSON comparison in `xtask/src/gpu/radv_archive.rs` for Clippy.
In `crates/stela-boot-core/src/dma_handoff.rs`, the follow-up reads each already-validated XSDT entry as a fixed eight-byte array.

## Silicross rebrand on December 12, 2026

The Silicross rebrand updated public documentation, Cargo metadata, CLI presentation, the names of deployable EFI artifacts, guest UI branding and CI. The original Stela logo files remain for attribution and history. The original Silicross SVG in `assets/silicross.svg` is the source for the guest app's raster icon. The existing package, firmware and guest compatibility identifiers are documented in the [build guide](BUILD.md#cli-and-artifact-names).
