# Security policy

Use [GitHub private vulnerability reporting](https://github.com/gnay2f/Silicross/security/advisories/new) for security and hardware-safety findings. Include the revision, affected path, observed behavior and a minimal synthetic reproduction when available. Remove machine identifiers and credentials from attachments. Keep security-sensitive details out of public issues while the report is reviewed.

The public source snapshot is an experimental research branch. It has no supported binary releases.

## Dependency advisories

The Phase 1 lockfiles update `zip` to 9.9.0 and `rustls` to 0.23.49, beyond the affected versions for the recorded Dependabot alerts. The update also addresses additional RustSec findings in the hosted and UEFI dependency graphs. [ZIP advisory](https://github.com/advisories/GHSA-m665-v7pm-7grj) · [Rustls security fixes](https://github.com/rustls/rustls/releases/tag/v%2F0.23.49)

RUSTSEC-2026-0387 remains open in both lockfiles through `crypto-bigint` 0.5.5. Upgrading it requires coordinating the restore-format verifier and the P-256/P-384 dependency stack, then requalifying cryptographic behavior. RustSec also reports `paste` as unmaintained in the UEFI lockfile. [RustSec advisory](https://rustsec.org/advisories/RUSTSEC-2026-0387.html)

Run `cargo audit -f Cargo.lock` and `cargo audit -f crates/stela-boot/Cargo.lock` against a current RustSec database. Report the database revision and distinguish unresolved vulnerabilities from maintenance advisories. Use the private reporting workflow above for newly discovered security issues.

## Hardware safety

Physical discovery with Scout or Observer, full-runtime execution, native AMDGPU initialization or command submission, physical display takeover, live USB/networking, guest Metal acceleration and macOS boot are unsupported. Earlier Scout and Observer results were obtained in isolated OVMF. Those results apply to the tested virtual configurations.

Keep work unprivileged and project-local. Use read-only discovery and the host's installed driver for reference work. Keep disks, partitions, the EFI System Partition, bootloader, firmware, UEFI variables, Secure Boot, SELinux, IOMMU, kernel protections, and network, SSH and remote-access configuration intact. Avoid flashing, rebooting or shutting down the host, GPU unbind or reset, VFIO, physical MMIO and unreviewed installer operations. Use disposable virtual storage and VM-specific keys for isolated EFI tests. Any future physical qualification requires separate authorization, independently reviewed containment and recovery, removable media and isolation of internal storage.

The full-runtime loader requires verified, continuous DMA ownership before calling `ExitBootServices`. AMD IVRS and Intel DMAR descriptions are checked using bounded reads. Missing, malformed, ambiguous and otherwise unsupported configurations fail closed. A valid table still yields a refusal because the runtime cannot prove a safe ownership transfer. There is no build option or runtime setting that admits an unproven handoff. Keep firmware mappings and DMA-visible backing intact while ownership or device quiescence is uncertain.
