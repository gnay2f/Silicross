<img src="assets/silicross.svg" width="84" height="84" alt="Silicross logo">

# Silicross

**Breaking architecture barriers.**

An experimental open-source Apple Silicon compatibility layer for x86-64 systems, focused on architecture translation, native graphics research, and hardware interoperability.

Silicross, formerly Stela-AMD, is an independently maintained derivative of [Stela](https://github.com/tylertms/Stela). Silicross is not endorsed by or affiliated with the original Stela creator, Apple, or AMD.

The AMD work focuses on RDNA 3, especially the Phoenix2 Radeon 740M (GFX1103) in the ASUS ROG Ally RC71L with Ryzen Z1 non-Extreme. It studies what would be needed to run a translated guest with AMD graphics, display and USB services.

> [!WARNING]
> **Physical execution is unsupported.** Keep this snapshot to unprivileged host tests and isolated virtual machines. Do not boot its EFI applications on physical hardware or change firmware, Secure Boot, IOMMU, or storage configuration. See the [hardware boundaries](SECURITY.md#hardware-safety).

| Area | Current status |
| --- | --- |
| UEFI and CPU translation | Source implements a 64-bit UEFI loader, an arm64e-to-x86-64 translator and an Apple Silicon platform model. The full runtime refuses an unproven DMA handoff before exiting firmware boot services. |
| Phoenix2 enablement | Firmware length and SHA-256 checks, GPU feature gating and Radeon 740M compatibility code are implemented. Vendor firmware is obtained separately under vendor terms. The [hosted execution fixture](docs/PHOENIX2.md) verifies a single shader and a dependent two-shader pipeline on the CPU for both modeled GFX1103 wave widths. The [independent Lavapipe lane](docs/PHOENIX2-VULKAN.md) verifies the equivalent Vulkan workload at subgroup size 8. |
| RDNA 3 and shader research | The experimental AMDGPU and Mesa RADV build path includes archive identity checks. Hosted research exercised a synthetic AIR-to-NIR corpus and GFX1103 ACO wave32 and wave64 code generation. Physical Stela GPU submission and guest Metal acceleration remain unqualified. |
| ASUS ROG Ally development | Earlier work exercised host Vulkan through Fedora's installed driver, isolated OVMF discovery and hosted Phoenix2 xHCI and AX88179 USB Ethernet fixtures. Ally display integration remains on hold. Physical USB and guest networking on the device are unqualified. |
| Native runtime | Continuous DMA ownership across firmware exit remains unimplemented for AMD-Vi and Intel VT-d. Physical GPU takeover, display, accelerated graphics and end-to-end macOS boot are unsupported by this snapshot. |

The host CLI is called `silicross`. The [build guide](docs/BUILD.md#cli-and-artifact-names) explains the new names and the compatibility identifiers retained from Stela.

The UEFI loader uses firmware services for early discovery and hands off to a freestanding runtime only after platform admission. The runtime models guest devices and integrates Linux driver code with native memory, interrupt and DMA services. The guest graphics research translates AIR to Mesa NIR and uses RADV/ACO for AMD code generation. See the [architecture and build guide](docs/BUILD.md).

- [Build and test](docs/BUILD.md)
- [Architecture and qualification boundaries](docs/ARCHITECTURE.md)
- [Development roadmap](docs/ROADMAP.md)
- [Contribute](CONTRIBUTING.md)
- [Report vulnerabilities and review hardware boundaries](SECURITY.md)
- [Research changes](CHANGELOG.md)
- [Source provenance and attribution](docs/PROVENANCE.md)

Project code is GPL-2.0-or-later. Per-file terms and component-specific distribution obligations are recorded in [LICENSE](LICENSE), [NOTICE](NOTICE) and [LICENSES](LICENSES/). This is a source-only snapshot. It includes synthetic test data and excludes macOS, vendor firmware, installation media and compiled deliverables.
