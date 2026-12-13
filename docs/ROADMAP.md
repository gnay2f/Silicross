# Development roadmap

## Phase 1 · Hosted engineering baseline

Keep locked builds and host suites green on Linux, macOS and Windows. Check both Rust lockfiles against a dated advisory database. Exercise archive size and output handling, authenticated TLS, the pre-exit DMA refusal, Phoenix2 xHCI profiles, and oracle inventory integrity in hosted CI. Target full agreement between the ignored-test declarations and the manifest. Track any remaining dependency advisory with its dependency path and upgrade gate.

## Next milestone · Repeatable hosted Phoenix2 submission and readback

This is the next implementation target because the repository already contains pinned firmware recipes, a native-archive admission check, synthetic AIR shaders and a hosted RADV/DRM-shim harness. The milestone uses those interfaces to establish one repeatable sequence from shader translation through readback.

1. Bind a checked-in synthetic workload, archive manifest and expected output digests to a source revision and toolchain identity.
2. Run the same workload in GFX1103 wave32 and wave64. Record an exact output comparison and the wrapper's completion status for each mode.
3. Add refusal cases for failed submission and missing completion. Require deterministic failures and evidence that the fixture retires each simulated allocation and fence.
4. Repeat from a clean checkout in an isolated hosted environment. Record inputs, results and limitations in a public receipt with machine-specific identifiers removed.

Success is a repeatable hosted result. Physical graphics, panel takeover and guest boot continue to require the [hardware safety gates](../SECURITY.md#hardware-safety).

## Later gates

- **CPU translation** Expand the recorded reference corpus and publish correctness counts plus separate cold-compile and warm-execution measurements for the same revision.
- **Display and DMA** Add model-based handoff tests for every enumerated requester, rollback transitions, and bounded timeout paths. Require ownership and quiescence evidence before any proposed firmware exit.
- **Device interoperability** Exercise USB reset, storage short reads and image integrity, and network recovery under virtual fault injection. Record the first failure and verify resources are released.
- **Guest boot** Progress through named checkpoints in a disposable VM with separately obtained permitted inputs. Record the last verified checkpoint and the first unsupported path before revising support claims.
