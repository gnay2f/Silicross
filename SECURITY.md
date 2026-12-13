# Security policy

Use [GitHub private vulnerability reporting](https://github.com/gnay2f/Silicross/security/advisories/new) for security and hardware-safety findings. Include the revision, affected path, observed behavior and a minimal synthetic reproduction when available. Remove machine identifiers and credentials from attachments. Keep security-sensitive details out of public issues while the report is reviewed.

The public source snapshot is an experimental research branch. It has no supported binary releases.

## Dependency advisories

The Phase 1 lockfiles update `zip` to 9.9.0 and `rustls` to 0.23.49, beyond the affected versions for the recorded Dependabot alerts. The update also addresses additional RustSec findings in the hosted and UEFI dependency graphs. [ZIP advisory](https://github.com/advisories/GHSA-m665-v7pm-7grj) · [Rustls security fixes](https://github.com/rustls/rustls/releases/tag/v%2F0.23.49)

Phase 2A addresses RUSTSEC-2026-0387 in both lockfiles with `crypto-bigint` 0.7.9. The affected 0.5.5 dependency reached restore verification directly through `stela-formats` RSA and indirectly through `elliptic-curve` via P-256 and P-384. These curves serve the SEP keystore and policy, WPA3 SAE, the TLS peer path, and host-only restore HPKE. The migration preserves the public RSA modulus, exponent and signature checks, the SAE wire format, and the restore HPKE suite and authentication checks. The freestanding target selects the upstream software SHA-2 backend. [RustSec advisory](https://rustsec.org/advisories/RUSTSEC-2026-0387.html)

The audit still reports the unmaintained `paste` crate in the UEFI graph. It also reports yanked `serde`, `serde_core` and `serde_derive` 1.0.229 in both graphs, and yanked `pin-project-lite` 0.2.17 in the hosted graph.

Run `cargo audit -f Cargo.lock` and `cargo audit -f crates/stela-boot/Cargo.lock` against a current RustSec database. Report the database revision and distinguish unresolved vulnerabilities from maintenance advisories. Use the private reporting workflow above for newly discovered security issues.

## Hardware safety

Physical discovery with Scout or Observer, full-runtime execution, native AMDGPU initialization or command submission, physical display takeover, live USB/networking, guest Metal acceleration and macOS boot are unsupported. Earlier Scout and Observer results were obtained in isolated OVMF. Those results apply to the tested virtual configurations.

Keep work unprivileged and project-local. Use read-only discovery and the host's installed driver for reference work. Keep disks, partitions, the EFI System Partition, bootloader, firmware, UEFI variables, Secure Boot, SELinux, IOMMU, kernel protections, and network, SSH and remote-access configuration intact. Avoid flashing, rebooting or shutting down the host, GPU unbind or reset, VFIO, physical MMIO and unreviewed installer operations. Use disposable virtual storage and VM-specific keys for isolated EFI tests. Any future physical qualification requires separate authorization, independently reviewed containment and recovery, removable media and isolation of internal storage.

The full-runtime loader requires verified, continuous DMA ownership before calling `ExitBootServices`. AMD IVRS and Intel DMAR descriptions are checked using bounded reads. Missing, malformed, ambiguous and otherwise unsupported configurations fail closed. A valid table still yields a refusal because the runtime cannot prove a safe ownership transfer. There is no build option or runtime setting that admits an unproven handoff. Keep firmware mappings and DMA-visible backing intact while ownership or device quiescence is uncertain.
