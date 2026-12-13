# Architecture and qualification boundaries

Silicross is an independent derivative of Stela. The freestanding UEFI entry discovers the platform while firmware services are live. The native runtime supplies memory, interrupts and device services. The guest engine uses an AArch64 decoder, x86-64 code generation and a modeled Apple Silicon platform. Registry dependencies, checked-in vendor subsets and native source pins are described in [provenance](PROVENANCE.md).

| Area | Implemented and exercised | Remaining qualification |
| --- | --- | --- |
| ARM64 to x86-64 | The compiler and runtime execute translated blocks. Hosted golden tests compare selected instruction results against recorded reference data. | Extend the differential corpus for memory ordering, atomics, exception boundaries and FP edge cases. Measure compile time and warmed execution separately with a fixed corpus and host profile. |
| Guest GPU commands and shaders | The modeled guest GPU path translates selected AIR to NIR. Synthetic tests cover workgroup ordering, multidimensional IDs and GFX1103 ACO wave32 and wave64 code generation. | Verify deterministic outputs and refusal paths for a fixed shader and command set. Prove resource lifetime, barriers and fence completion end to end in the hosted harness. |
| RDNA 3 and Phoenix2 | Radeon 740M (GFX1103) is recognized. Firmware recipes pin lengths and digests. Native-archive admission and the hosted RADV/DRM-shim harness cover separate parts of the build and device interfaces. | Validate archive and compiler identity, shader submission, readback and cleanup together through the hosted harness. Real native graphics execution remains unsupported. |
| DCN display | Display experiments have separate review and build history. Physical display integration remains on hold. | Establish a model of panel and link sequencing, VRAM and display ownership, rollback and reset. Require an isolation review before any real display handoff. |
| AMD-Vi and DMA | Bounded ACPI discovery checks AMD IVRS and Intel DMAR. Hosted tests exercise refusal with active firmware translations, multiple bus masters, and pending work. The production gate remains closed. | Prove a continuous per-requester ownership transfer and teardown in an isolated model before proposing changes to production admission. |
| USB, storage and networking | Hosted xHCI, AX88179, and ECM/NCM paths and storage and network fixtures exercise bounded operations. | Add repeatable virtual attach, disconnect, short-transfer and reset sequences. Observe no work or ownership beyond a refused or torn-down request. |
| macOS guest boot | The source models guest hardware and includes boot preparation and archive handling. | Record the first unsupported transition in a disposable VM with user-provided permitted media. End-to-end guest boot and acceleration remain unsupported. |

## Interface review

- ZIP readers select named members, validate paths and apply size bounds. Copying, receipt publication and stored range reads check the declared extent. ZIP CRCs and receipt hashes establish data integrity. Source authentication is tracked separately.
- TLS uses the configured trust store and peer-name validation. The freestanding verifier checks certificate validity over the admitted time interval. Hosted tests cover missing trust, truncated records, and revoked time admission. A separate OpenSSL peer covers successful authenticated exchanges.
- The unsafe Rust review in this phase covered the tested device handoff boundary and the hosted graphics test entry. The latter requires its DRM shim marker before opening a render node. The DMA and IOMMU production code kept its fail-closed behavior. Native FFI, pointer validity, interrupt lifetimes and MMIO remain review obligations before hardware qualification.
- Firmware content is checked against the selected recipe. Raw captures and firmware payloads stay outside the repository. Native archive qualification is tied to upstream pins and build identity.

The [hardware policy](../SECURITY.md#hardware-safety) defines the boundary for execution. The [roadmap](ROADMAP.md) lists the evidence needed to advance it.
