# Source provenance and attribution

Silicross is the independently maintained continuation of Stela-AMD, derived from GPL-licensed Stela source published by Tyler Smith and the Stela contributors. The original source and attribution are available at the [Stela v0.5.0 revision](https://github.com/tylertms/Stela/tree/cd732c12f6c4d0fdfb5fffba2f68c09f2bbf21fc), with earlier history also available through the [bri1248 fork](https://github.com/bri1248/stela). The Phoenix2 firmware-catalog changes adapt the Radeon 740M portion of [upstream commit 7bb27902](https://github.com/tylertms/Stela/commit/7bb27902b0fafb484bf2011b8e8774bc04cc0e3e). Silicross is not endorsed by or affiliated with the original Stela creator, Apple, or AMD.

This source-only snapshot comes from development revision `91fc2d39554e493172cb25caa492ae389f2cc954` on `amd/ally`. The public Git history begins with the audited Stela-AMD snapshot and includes the subsequent Silicross rebrand in the same repository. The source headers, [upstream notice](../NOTICE) and [license texts](../LICENSES/) preserve the existing credits and terms. [Source changes](SOURCE-CHANGES.md) records the development authorship, dates and paths changed since Stela v0.5.0.

## Third-party inputs

The gitlinks and [submodule configuration](../.gitmodules) point to the original upstreams. Their source is fetched separately and retains its original terms. The source snapshot includes local build patches and their headers.

| Component | License and attribution |
| --- | --- |
| Linux | GPL-2.0-only and per-file terms, including the Linux syscall exception where specified. Stela's existing port attributions are in [NOTICE](../NOTICE). |
| Mesa and libdrm | MIT and per-file terms. Graphics build patches live in [third_party/patches](../third_party/patches). |
| LLVM and libc++ | Apache-2.0 with the LLVM exception and per-file terms. |
| XNU headers | APSL-2.0 and per-file notices. The pinned source is Apple's public open-source XNU distribution. |
| Mbed TLS 3.6.7 | Apache-2.0 or GPL-2.0-or-later, with the GPL option used for the native build. The source subset and [upstream manifest](../third_party/mbedtls/UPSTREAM.json) accompany the [original license](../third_party/mbedtls/LICENSE). |
| smoltcp 0.14.0 | [0BSD](../third_party/smoltcp/LICENSE-0BSD.txt), with the [recorded patch and upstream hashes](../third_party/smoltcp/stela/). |
| Cargo dependencies, ported code and Spleen font | The workspace and boot lockfiles identify registry inputs. [NOTICE](../NOTICE) and [LICENSES](../LICENSES/) cover the terms and copyright notices. |

The source licenses are distinct from the terms of linked programs. See [NOTICE](../NOTICE) for the applicable terms and corresponding-source requirements before distributing a build. Firmware recipes and checksum pins are included as source. Firmware payloads remain separate vendor inputs. No macOS installer, Apple binary, build cache or firmware image is distributed here.

The APFS, ACPI and TLS binaries under test fixtures are synthetic test data. The public, deterministic loopback TLS identities include DER test keys used by the test code. They must never be used for authentication outside tests.

## Phase 1 dependency updates

The original [Stela notice](../NOTICE) remains the record of the source snapshot's original dependency and port attribution. The current Cargo lockfiles record the updated registry sources and checksums. The crate archives carry the copyright notices and full license choices for their own versions.

The updated ZIP crate, Ruzstd, Nix and Tokio have MIT terms. Rustls offers MIT, Apache-2.0 and ISC. The hosted X25519 reference crates use BSD-3-Clause, with Fiat Crypto available under MIT, Apache-2.0 or BSD-1-Clause. The updated trust roots retain CDLA-Permissive-2.0. Constant-time equality is available under CC0-1.0, MIT-0 or Apache-2.0, and the remaining new or updated registry crates offer MIT terms. These dependency choices preserve the component-specific license treatment in the original notice.

The Phase 2A RustCrypto and HPKE migration adds registry releases available under MIT or Apache-2.0. Fiat Crypto also offers BSD-1-Clause. Both lockfiles retain registry checksums and the existing component notices.
