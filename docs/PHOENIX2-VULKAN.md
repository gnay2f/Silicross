# Phase 2C · Independent software Vulkan qualification

Mesa Lavapipe executes the original [GLSL producer](../ally/tests/vulkan/produce.comp) and [GLSL consumer](../ally/tests/vulkan/consume.comp) as SPIR-V through the standard Vulkan loader. The shaders implement the same 64 invocations, 256-byte data extents, seeds and XOR operations as the [Phase 2B workloads](PHOENIX2-DEPENDENT.md). The software lane uses a separate driver, separate compiler, standard Vulkan descriptors and ordinary submission. The Phase 2A and Phase 2B RADV/DRM model is a separate qualification.

## Reproduce on Linux

Provide the pinned Mesa source checkout for its Vulkan headers, Clang and the system Vulkan loader, a Lavapipe ICD, and a prefix containing the pinned Fedora x86-64 tools below. The original RPMs can be signature-checked with the Fedora signing key and extracted into a local prefix with `rpm2cpio` and `cpio`. The launcher verifies the compiler, validator, validation layer, and directly used SPIR-V libraries by SHA-256 before building. The public receipt records the tested driver, loader, toolchain, workload, runner, and output identities.

| Fedora RPM | Version | SHA-256 of the tested package |
| --- | --- | --- |
| `glslang` | 16.3.0-2.fc45 | `1c6480a9216ca261f00154120ad6ba1dad58744893a450607accea0199c1dfa6` |
| `spirv-tools` | 2026.2-3.fc45 | `71d720fab0a321ee21468f8b9bce6b8687c0aaf470ff718a7609ecbe07492512` |
| `spirv-tools-libs` | 2026.2-3.fc45 | `ad5a47c05d8c45968188b48df729de143ab689b07bc65500fd3917db609eb578` |
| `vulkan-validation-layers` | 1.4.350.0-3.fc45 | `37d0c8f43da03dba0a7d5088393b73eedc1c9fb4675e5dcd0570735af196bfd9` |

Use an unprivileged account with working Bubblewrap user, PID and network namespaces. Set `VULKAN_TOOLS` to the extracted prefix's `usr` directory and `CC` to the Clang executable.

```sh
cargo xtask gpu fetch
python3 ally/tests/vulkan/qualify.py build --tools "$VULKAN_TOOLS" --cc "${CC:-clang}" --out target/phase2c-vulkan
python3 ally/tests/vulkan/qualify.py software --tools "$VULKAN_TOOLS" --out target/phase2c-vulkan --receipt target/phase2c-vulkan/software.json
python3 -m unittest discover -s ally/tests/vulkan
```

The launcher assembles each shader separately with glslang and requires `spirv-val --target-env vulkan1.3` to pass. It exposes only the selected ICD, pinned validation layer, required read-only userspace files, a synthetic `/dev`, and an empty `/sys` to the software process. The executable independently requires the Mesa llvmpipe driver ID, a CPU Vulkan device, and absence of `/dev/dri`. The [Phase 2C receipt](qualification/phoenix2-phase2c.json) covers two clean checkouts and repeated isolated processes.

## What the software run verifies

- Execute A0, A1, B0, B1 on one compute queue. A signals timeline point 7 on a different semaphore for each chain. B waits on its chain's point at the compute stage. The four fences begin unsignaled and complete within the per-fence limit.
- Both stages record shader-write to host-read barriers on the written extents, allocate coherent host-visible memory and verify guard bytes after completion. Check all 256 bytes of each intermediate and final against the independent Phase 2B reference and pinned SHA-256 values.
- Query default and required compute subgroup sizes. Each shader writes `gl_SubgroupSize` into its own proof buffer, and the host checks all 64 values before accepting results. This driver qualifies size 8 in both default and required-size pipelines. Sizes 32 and 64 are reported as unsupported by this ICD. The 64 invocations remain the workgroup size.
- Require Khronos validation and synchronization validation, with zero warnings or errors in valid submissions. A software-only positive control records two transfers with a write-after-write hazard, expects the synchronization diagnostic and discards the command buffer before submission. A separate valid submission specializes the consumer XOR mask to 84. The host verifies the mutated bytes and rejects them against the normal reference.
- Retire all buffers, allocations, mappings, fences and timelines after completed work. Destroy the command and descriptor pools, pipelines, modules, layouts and Vulkan device/instance. Report allocation peak and counts. A queue error or timeout exits the subprocess with unresolved ownership and lets process exit close the render fd.

The software driver establishes portability of the shader and Vulkan synchronization contract for this workload. Cache coherency, display behavior, device recovery and guest acceleration on physical AMD hardware require separate evidence. See the [Vulkan synchronization specification](https://docs.vulkan.org/spec/latest/chapters/synchronization.html), [Vulkan subgroup guide](https://docs.vulkan.org/guide/latest/subgroups.html), and [loader driver selection documentation](https://github.com/KhronosGroup/Vulkan-Loader/blob/main/docs/LoaderDriverInterface.md).

## Separately authorized physical comparison

The `physical` subcommand requires a separately approved full commit SHA, a clean checkout, and the exact invocation below. It checks Fedora, ASUS RC71L DMI and the Ryzen Z1 non-Extreme name, a unique ASUS AMD `1002:15c8` AMDGPU render node, and ordinary render-node permissions. It binds only that render node and its PCI sysfs subtree into an offline namespace. Vulkan must identify the device as integrated RADV with the same PCI vendor/device ID and matching DRM render major/minor numbers. This path executes only valid workloads at explicitly supported sizes 32 or 64 and records unsupported sizes separately. The software fault and mutation controls are excluded from the physical path.

Run only on an idle device with a readable kernel journal, CPU and GPU thermal sensors, and ordinary access to the existing render node. Preflight requires both temperatures below 80 °C, at least 512 MiB available host memory, GPU busy time at or below 20%, and no relevant AMDGPU or IOMMU faults in the preceding two minutes. A read-only monitor continues checking thermals, available memory and the kernel journal throughout. The instrumented application device allocations are capped at 8 MiB, each fence wait is capped at 100 ms, and the process watchdog is 30 seconds. The harness stops submitting after an error, mismatch or health refusal. On a fault, follow the machine owner's normal recovery procedure under separate authorization. The sanitized receipt excludes kernel log text, device paths, serials and bus addresses.

With `VULKAN_TOOLS` defined as above and the pinned artifacts already built, the proposed invocation is:

```sh
python3 ally/tests/vulkan/qualify.py physical --tools "$VULKAN_TOOLS" --out target/phase2c-vulkan --receipt target/phase2c-vulkan/physical.json --authorize <approved-full-commit-sha>
```

Approval must name the commit, this invocation, the intended RC71L, and the installed AMDGPU/RADV stack. Phase 2C qualifies the software path and tests the host-independent admission checks. The physical device, thermal readings, kernel monitoring permissions, and physical execution remain unverified.
