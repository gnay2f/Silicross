# Security policy

Use [GitHub private vulnerability reporting](https://github.com/gnay2f/Silicross/security/advisories/new) for security and hardware-safety findings. Include the revision, affected path, observed behavior and a minimal synthetic reproduction when available. Remove machine identifiers and credentials from attachments. Keep security-sensitive details out of public issues while the report is reviewed.

The public source snapshot is an experimental research branch. It has no supported binary releases.

## Dependency advisories

The pinned `zip` and `rustls` dependencies have open Dependabot alerts. The critical `zip` alert affects the pinned dependency version in the CLI and development tools. See the [zip advisory](https://github.com/advisories/GHSA-m665-v7pm-7grj) and [rustls advisory](https://github.com/advisories/GHSA-c8m5-c952-6cm4).

## Hardware safety

Physical discovery with Scout or Observer, full-runtime execution, native AMDGPU initialization or command submission, physical display takeover, live USB/networking, guest Metal acceleration and macOS boot are unsupported. Earlier Scout and Observer results were obtained in isolated OVMF. Those results apply to the tested virtual configurations.

Keep work unprivileged and project-local. Use read-only discovery and the host's installed driver for reference work. Keep disks, partitions, the EFI System Partition, bootloader, firmware, UEFI variables, Secure Boot, SELinux, IOMMU, kernel protections, and network, SSH and remote-access configuration intact. Avoid flashing, rebooting or shutting down the host, GPU unbind or reset, VFIO, physical MMIO and unreviewed installer operations. Use disposable virtual storage and VM-specific keys for isolated EFI tests. Any future physical qualification requires separate authorization, independently reviewed containment and recovery, removable media and isolation of internal storage.

The full-runtime loader requires verified, continuous DMA ownership before calling `ExitBootServices`. AMD IVRS and Intel DMAR descriptions are checked using bounded reads. Missing, malformed, ambiguous and otherwise unsupported configurations fail closed. A valid table still yields a refusal because the runtime cannot prove a safe ownership transfer. There is no build option or runtime setting that admits an unproven handoff. Keep firmware mappings and DMA-visible backing intact while ownership or device quiescence is uncertain.
