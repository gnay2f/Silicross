# Contributing

Use a focused pull request with the behavior change, the test commands and results, and the hardware boundary it reaches. Prefer reproducible synthetic fixtures and unprivileged hosted checks. Follow the [build guide](docs/BUILD.md) and keep the existing refusal and ownership checks in place.

- Keep upstream copyright, SPDX and license notices. Identify the upstream project, revision, files and license for every imported component or port.
- For RDNA 3, state whether the result came from CPU execution, shader compilation, a hosted Vulkan driver, an isolated virtual machine, or a physical path. Include only evidence that can be shared publicly.
- Strip serials, complete EDIDs, MAC addresses, machine UUIDs, account names, local paths and credentials from logs. Share minimal output. Keep disk images, firmware, private traces and binaries out of pull requests.
- Use GitHub issues for ordinary defects. Use the [security policy](SECURITY.md) for vulnerabilities or device-safety concerns.
