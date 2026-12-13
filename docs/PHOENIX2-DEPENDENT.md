# Phoenix2 dependent dispatch qualification

Phase 2B exercises the hosted Radeon 740M profile for the ASUS ROG Ally RC71L with Ryzen Z1 non-Extreme. The [Phase 2A procedure](PHOENIX2.md#reproduce-the-qualification) now produces both the single-dispatch receipt and `target/gpu/radv-host/test/phoenix2-dependent.json`. The [public verification receipt](qualification/phoenix2-phase2b.json) records the two build and run locations by result, with local paths omitted.

## Workload and reference

`llvm-as` 23.1.6 assembles each original synthetic AIR fixture independently. The existing [producer](../ally/tests/phoenix2-execute.ll) computes `A[i] = seed[i] ^ i` in place. The [consumer](../ally/tests/phoenix2-consume.ll) loads that intermediate buffer and stores `B[i] = A[i] ^ 85` in a separate final buffer. Both use one workgroup of 64 invocations. The runner pins the source and bitcode, records the compiler inputs, checks RADV metadata, and pins the executable machine code. Dispatch B has identical machine-code bytes at both widths. The required subgroup size and the PM4 wave bit are independently checked for each run.

The positive case submits and completes A0, A1, B0, B1. The two chains use different initial data, disjoint storage allocations, and different timeline semaphores that signal the same numeric point. The comparison checks every intermediate and final byte. This standalone calculation reproduces the four expected SHA-256 digests without invoking the driver or interpreter.

```python
from hashlib import sha256
from struct import pack

for seed in (0x80ff0100, 0x314289b0):
    reference = [(seed + i * 0x10101) ^ i for i in range(64)]
    print(*(sha256(b"".join(pack("<I", word ^ mask) for word in reference)).hexdigest()
            for mask in (0, 85)))
```

## Synchronization and ownership

The producer signals timeline point 7 and a fence. The model observes an initial timeout to identify the exact Vulkan fence's DRM sync handle. It checks that the submission signals that handle and allows only its wait to complete a modeled job. The harness waits for A's fence before submitting B on the same compute queue. B still submits an explicit wait for point 7 at the compute stage. The model checks the actual RADV DRM wait chunk against the producer's handle **and** point, validates the pushed ranges from PM4 and resolves them to resident shim backing. LLVM MC decodes the uploaded machine code. The interpreter loads the intermediate from the same GEM bytes that A committed at completion. A different completed producer is insufficient, regardless of the numeric timeline value it signaled.

Both commands request a compute shader write to host read memory barrier and use host-visible, host-coherent memory. The model checks for a post-dispatch GFX11 `ACQUIRE_MEM` packet requesting GL2 writeback and opens its readback gate only after completion. This checks that the expected synchronization was encoded and honored by the CPU model. Cache and memory coherency on the physical GPU require separate evidence. The simulator processes one outstanding job at a time with no concurrent queues, general wait-before-signal timeline scheduling, noncoherent mappings, interrupts, or physical cache operations.

| Scenario | Checked behavior |
| --- | --- |
| Missing wait and early consumer | The workload contract requires A completion and its exact timeline edge. The early case leaves A pending, refuses B and cancels A. |
| Cross-chain buffer and timeline substitution | Two completed producers are present. The workload contract rejects foreign backing and separately rejects a foreign timeline at the same point. |
| Overlapping ranges | The model rejects overlapping read/write extents for this shader before execution. |
| Rejected B and unknown DRM sync object | An injected submission error and an unknown sync handle fail at the modeled driver boundary. The fixture passes valid Vulkan objects to RADV. |
| Canceled B and premature readback | The bounded fence wait can time out. Reading pending data is refused. Canceling an outstanding job preserves the destination snapshot. The timeout path leaves the application fence unsignaled. The early-consumer case checks the pending signals before RADV device-loss wakeups. |
| Pending resource destruction | A test-only GEM close and sync object destroy probe is refused at the shim's ioctl boundary while it owns the job. The application keeps the live Vulkan objects until model retirement. |
| Omitted host barrier | B completes, but the expected writeback packet and host visibility proof are absent. Readback stays closed. |
| Stale, partial and corrupted A writes | B executes using the resulting GEM contents. The independent checks prove the mutation propagates to B and reject both byte arrays as qualification evidence. |

Missing edges, overlapping or substituted ranges, and early use are violations of this application's dataflow contract. Ordinary Vulkan drivers are not expected to detect arbitrary shader memory dependencies or application lifetime errors. The premature-close and cancel behavior is this fixture's policy for retiring simulated ownership. It does not characterize Linux GEM reference counting, Vulkan cancellation, GPU reset, or production DMA/IOMMU behavior.

Every case runs twice in fresh isolated processes per checkout and must return the expected job counts. BO creation/close, GPU VA map/unmap, CPU map/unmap and sync create/destroy must balance. Boundary canaries must survive teardown, and refusal cases may not emit accepted readback. The test receives no physical device nodes.

## Proposed next physical comparison

The [Phase 2C software and physical-launcher guide](PHOENIX2-VULKAN.md#separately-authorized-physical-comparison) records the software Vulkan results and provides the separately authorized physical invocation.

This is a separate experiment requiring explicit authorization for the named RC71L, the driver in use, the exact workload revision, and a bounded invocation. Review [hardware safety](../SECURITY.md#hardware-safety) before asking for that authorization.

1. Confirm the machine is the Z1 non-Extreme Radeon 740M using read-only PCI and Vulkan properties. Record sanitized Fedora, kernel, RADV and compiler versions and device PCI vendor/device IDs. Exclude serials, PCI addresses, DRM paths and logs containing other devices or user data from the public receipt. Require a healthy existing AMDGPU driver and the caller's ordinary render-node access. Require timeline semaphores, a compute queue, host-visible coherent storage, and advertised required compute subgroup sizes for each wave.
2. Prepare two independently reviewed synthetic GLSL/SPIR-V workloads with exactly the formulas above. Pin source and SPIR-V digests and validate the shaders and Vulkan synchronization in a disposable software-Vulkan run first. Use explicit timeline and compute-to-host barriers, as well as the standard Vulkan validation layer with synchronization validation when available. Each unsupported capability is a separate blocked result.
3. Use an unprivileged, offline process with access limited to its working directory, required system libraries and the selected existing render node. Use one compute queue, the two small buffers per chain, at most 8 MiB of application device allocations, and no swapchain or presentation. Run two chains once per wave in separate processes. Use finite waits capped at 100 ms per fence and a 30-second watchdog. Keep an authorized, read-only observer for AMDGPU resets, timeouts, faults, or desktop impact.
4. Compare all 256 bytes for each intermediate and final buffer, their digests against the hosted reference above, and every canary. Preserve subgroup and completion evidence. Stop on the first timeout, device loss, reset, validation error, health regression, or byte mismatch. Retire resources from jobs known to have completed. For an ownership failure stop submissions and exit through the normal userspace or watchdog path. Follow the host owner's ordinary driver recovery procedure only if separately authorized. Do not run the hosted invalid synchronization or destruction injections on the physical device.

The proposed comparison would qualify these synthetic computations through Fedora's existing kernel driver and RADV. Guest Metal acceleration, display ownership, EFI execution, firmware changes and DMA ownership transfer are outside the experiment.
