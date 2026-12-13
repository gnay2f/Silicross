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
cargo test --locked -p silicross-cli -p stela-boot-core -p stela-loader -p stela-formats -p stela-tls -p stela-dev -p xtask
cargo test --locked -p stela-drivers --lib phoenix2_xhci_controllers_use_standard_profile_dma_and_streams
cargo build --locked -p stela-loader --no-default-features --target x86_64-unknown-uefi
```

The host suites cover firmware metadata, the boot-core refusal logic, format and TLS fixtures, and CLI behavior. The UEFI target command builds a freestanding loader library. In a sandbox that blocks loopback sockets, TLS peer tests may require an isolated environment that permits loopback. The synthetic TLS private keys are public test fixtures for loopback, never production identities. The tiny APFS volumes contain generated test content. Their generators sit alongside them in `crates/stela-formats/tests/fixtures/apfs/`.

For the independent TLS peer, use a Python linked against OpenSSL that can select X25519 with `SSLContext.set_ecdh_curve`. CI uses Python 3.14.5. Run it with loopback available:

```sh
STELA_TEST_OPENSSL_PYTHON="$(command -v python3)" cargo test --locked -p stela-tls independent_openssl_protocol_peer_accepts_every_suite_and_key_exchange -- --ignored
```

See the [external oracle inventory](QUALIFICATION.md) for input requirements and safety boundaries.

## Locked and reproducible builds

Record `git rev-parse HEAD`, `rustc -Vv`, `clang --version`, the host target triple, and the lockfile hashes from the same checkout. Fetch dependencies with `cargo fetch --locked` for the root workspace and again with `--manifest-path crates/stela-boot/Cargo.toml` for the UEFI workspace. Cargo verifies the registry crate checksums in both lockfiles. CI also pins checkout and cache actions to upstream commit SHAs. Read the pinned submodule revisions and per-file notices before using the native build toolchain.

On Linux, compare two fresh host CLI builds from the same checkout with the same linker, compiler, target and environment:

```sh
first=$(mktemp -d)
second=$(mktemp -d)
CARGO_INCREMENTAL=0 CARGO_PROFILE_DEV_DEBUG=0 CARGO_TARGET_DIR="$first" cargo build --locked --offline -p silicross-cli
CARGO_INCREMENTAL=0 CARGO_PROFILE_DEV_DEBUG=0 CARGO_TARGET_DIR="$second" cargo build --locked --offline -p silicross-cli
cmp "$first/debug/silicross" "$second/debug/silicross"
sha256sum "$first/debug/silicross" "$second/debug/silicross"
```

This check covers the host CLI binary for the recorded environment. Native EFI archives have their own dependency identity checks and require a separate pinned-toolchain comparison.

## UEFI and graphics development

`crates/stela-boot` is the freestanding UEFI application. `stela-boot-core` contains host-testable boot logic, including the pre-exit DMA ownership gate. `stela-compiler` and `stela-engine` translate and execute guest code. `stela-soc` models the guest platform. `stela-driver-gpu` and the native build tooling under `xtask` contain the shader and GPU integration.

The experimental EFI build entry point is `cargo xtask boot build --experimental-amd`. It requires Clang, LLD, libclang, Python 3.10 or newer, host C and C++ tools, and the pinned native sources in [the provenance guide](PROVENANCE.md#third-party-inputs). The build tooling prepares pinned checkouts, applies the supplied patches and builds the native archives. The first build requires network access and can take substantial time and disk space. The experimental AMD mode rejects release configuration. Any resulting EFI is for offline inspection and isolated VM research under the [hardware safety policy](../SECURITY.md#hardware-safety).

Prior engineering runs exercised the AIR synthetic corpus on the CPU, ACO shader generation for both GFX1103 wave sizes, native archive admission, and hosted USB and networking fixtures. These checks cover those specific interfaces. Physical GPU or USB initialization, the proposed display integration, a successful DMA ownership transition and end-to-end guest boot remain open.
