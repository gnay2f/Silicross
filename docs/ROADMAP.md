# Development roadmap

## Phase 1 · Hosted engineering baseline

Keep locked builds and host suites green on Linux, macOS and Windows. Check both Rust lockfiles against a dated advisory database. Exercise archive size and output handling, authenticated TLS, the pre-exit DMA refusal, Phoenix2 xHCI profiles, and oracle inventory integrity in hosted CI. Target full agreement between the ignored-test declarations and the manifest. Track any remaining dependency advisory with its dependency path and upgrade gate.

## Phase 2A · Phoenix2 execution model

Qualify a pinned synthetic shader from AIR through NIR, RADV and ACO on the GFX1103 profile. Submit both wave modes to an isolated DRM shim, interpret the submitted machine code on the CPU, compare the readback with an independent reference, and account for modeled resources after success and injected failures. See the [scope and reproduction instructions](PHOENIX2.md).

## Phase 2B · Checked dispatch ordering

The [hosted dependent fixture](PHOENIX2-DEPENDENT.md) submits two independently compiled shaders for both subgroup sizes. It checks the exact intermediate and final data, the producer timeline and backing buffer, completion, host visibility, cancellation and resource retirement. The evidence covers a 64-invocation workgroup in each dispatch and two independent chains on one queue.

## Next milestone · Fedora Vulkan comparison

Build and review a small, independently authored SPIR-V equivalent. Run it against software Vulkan with validation before requesting separate authorization for a bounded physical comparison through Fedora's existing AMDGPU driver. Compare both subgroup sizes with the hosted byte and digest reference under the [qualification plan](PHOENIX2-DEPENDENT.md#proposed-next-physical-comparison).

## Later gates

- **CPU translation** Expand the recorded reference corpus and publish correctness counts plus separate cold-compile and warm-execution measurements for the same revision.
- **Display and DMA** Add model-based handoff tests for every enumerated requester, rollback transitions, and bounded timeout paths. Require ownership and quiescence evidence before any proposed firmware exit.
- **Device interoperability** Exercise USB reset, storage short reads and image integrity, and network recovery under virtual fault injection. Record the first failure and verify resources are released.
- **Guest boot** Progress through named checkpoints in a disposable VM with separately obtained permitted inputs. Record the last verified checkpoint and the first unsupported path before revising support claims.
