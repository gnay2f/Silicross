# Build and test

## CLI and artifact names

The host executable is `silicross` (`silicross.exe` on Windows), built from Cargo package `silicross-cli`.

```sh
cargo build --locked -p silicross-cli
cargo run --locked -p silicross-cli -- --version
```

Scripts that launch the former `stela` executable need the new executable name. The command options are unchanged. Internal Rust library imports keep `stela_cli`; the package sources remain in `crates/stela-cli`.

`cargo xtask dist` names its host output `target/release/silicross` (or `silicross.exe`) and its deployable EFI output `silicross-dist.efi`. The release boot build emits `silicross-deploy.efi`, and the experimental AMD boot build emits `silicross-experimental-amd.efi`. The raw development UEFI target still builds as `stela.efi`.

Existing installation layouts and readers retain `EFI/stela/`, `stela.cfg`, the `STELA` volume label, and the `STELA_*` build inputs such as `STELA_EFI`. Serialized setup, restore, boot and machine-state formats and guest wire/ABI identifiers retain their existing `Stela` values. The optional macOS guest utility displays Silicross and keeps the established `Stela.app` bundle path, executable, and bundle identifier for package discovery and upgrades.

## Host checks

Use Git, Rust 1.99.1 with the components and targets in [rust-toolchain.toml](../rust-toolchain.toml), a host C toolchain and Clang/LLVM. A Linux x86-64 host is the reference environment for the AMD work. Cargo obtains the registry dependencies pinned in the lockfiles. Run from the repository root.

```sh
cargo test --locked -p stela-boot-core -p stela-loader -p stela-formats -p stela-tls
cargo test --locked -p silicross-cli --lib
cargo build --locked -p stela-loader --no-default-features --target x86_64-unknown-uefi
```

The host suites cover firmware metadata, the boot-core refusal logic, format and TLS fixtures, and CLI behavior. The UEFI target command builds a freestanding loader library. In a sandbox that blocks loopback sockets, TLS peer tests may require an isolated environment that permits loopback. The synthetic TLS private keys are public test fixtures for loopback, never production identities. The tiny APFS volumes contain generated test content. Their generators sit alongside them in `crates/stela-formats/tests/fixtures/apfs/`.

## UEFI and graphics development

`crates/stela-boot` is the freestanding UEFI application. `stela-boot-core` contains host-testable boot logic, including the pre-exit DMA ownership gate. `stela-compiler` and `stela-engine` translate and execute guest code. `stela-soc` models the guest platform. `stela-driver-gpu` and the native build tooling under `xtask` contain the shader and GPU integration.

The experimental EFI build entry point is `cargo xtask boot build --experimental-amd`. It requires Clang, LLD, libclang, Python 3.10 or newer, host C and C++ tools, and the pinned native sources in [the provenance guide](PROVENANCE.md#third-party-inputs). The build tooling prepares pinned checkouts, applies the supplied patches and builds the native archives. The first build requires network access and can take substantial time and disk space. The experimental AMD mode rejects release configuration. Any resulting EFI is for offline inspection and isolated VM research under the [hardware safety policy](../SECURITY.md#hardware-safety).

Prior engineering runs exercised the AIR synthetic corpus on the CPU, ACO shader generation for both GFX1103 wave sizes, native archive admission, and hosted USB and networking fixtures. These checks cover those specific interfaces. Physical GPU or USB initialization, the proposed display integration, a successful DMA ownership transition and end-to-end guest boot remain open.
