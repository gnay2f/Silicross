# Changelog

## Phase 2C independent software Vulkan qualification

- Execute separate pinned GLSL/SPIR-V producers and consumers through Lavapipe, compare the Phase 2B byte references and verify the shader-observed default and explicitly requested subgroup size 8.
- Check timeline dependencies, visibility barriers, validation diagnostics, guard bytes, mutation detection and resource retirement with no physical device nodes exposed.
- Prepare an unprivileged, separately authorized RADV comparison launcher with hardware admission, read-only health monitoring and bounded execution.

## Phase 2B Phoenix2 dependent dispatch qualification

- Qualify a second synthetic AIR shader that consumes the first shader's GEM-backed output for GFX1103 wave32 and wave64.
- Check the exact inter-dispatch timeline edge, disjoint resource backing, GFX11 host visibility request, completion and retirement.
- Reject synchronization and resource faults and detect stale, partially committed and corrupted intermediate data.
- Classify the broader ignored-test baseline, update the GitHub cache action runtime and document the separate physical comparison gate.

## Phase 2A Phoenix2 hosted qualification

- Resolved RUSTSEC-2026-0387 in both lockfiles with crypto-bigint 0.7.9 and coordinated P-256, P-384 and HPKE upgrades. Qualified the retained restore verification behavior and the freestanding build.
- Added a pinned synthetic AIR shader and a hosted GFX1103 execution check that follows RADV submission through CPU interpretation, modeled completion and exact readback for wave32 and wave64.
- Added deterministic submission, metadata, buffer, allocation, synchronization, interruption and readback failures with resource retirement checks.
- Documented the Radeon 740M qualification profile and the next hosted milestone for inter-dispatch ordering.

## Phase 1 security and hosted qualification

- Updated the locked ZIP, TLS and additional affected dependencies, and removed unused object decompression support from the development tool.
- Bounded ZIP copy and read paths and added extraction regressions for byte limits and existing receipts.
- Registered the Phoenix2 and retained-native qualification tests with their prerequisites. Restored the independent OpenSSL loopback fixture and added hosted engineering checks to Linux CI.
- Documented the remaining cryptography advisory, hardware qualification boundaries and the next hosted Phoenix2 milestone.

## Silicross rebrand

- Continued Stela-AMD as Silicross in the existing repository, with a new project logo and updated attribution and compatibility documentation.
- Renamed the host executable to `silicross`, its Cargo package to `silicross-cli`, and the deployable EFI build outputs to Silicross names.
- Updated the guest utility's display name and icon. The established bundle identity, on-disk formats, EFI paths, and safety gates remain compatible.

## Initial public research snapshot

Based on the Stela v0.5.0 source revision and the December 7, 2026 development checkpoint.

- Added Phoenix2 firmware catalog entries and verification for thirteen vendor inputs.
- Added an experimental Phoenix2 AMDGPU and RADV build path with native archive admission and deterministic build identity.
- Added isolated Scout and Observer UEFI discovery tools and pre-exit DMA ownership refusal for both AMD-Vi and Intel VT-d.
- Extended hosted AIR translation checks for workgroup ordering, multidimensional IDs and GFX1103 wave32 and wave64 generation.
- Integrated hosted Phoenix2 xHCI, AX88179 and guest ECM/NCM compatibility work. Physical USB and live guest networking remain unqualified.
- Deferred the proposed Phoenix2 display integration. Physical startup, native GPU submission and accelerated macOS remain unsupported.
