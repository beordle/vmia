# Contributing to VMIA

Thank you for your interest in contributing to VMIA!

## Prerequisites

- **Zig 0.15.2**: `pip install ziglang==0.15.2` (or download a release tarball and set `ZIG=/path/to/zig`)
- **moon 2.6.8**: `curl -fsSL https://moonrepo.dev/install/moon.sh | bash -s -- 2.6.8`
- **macOS**: Xcode Command Line Tools (`xcrun`, `clang`)
- **WebAssembly / JS checks**: Node.js 22+

## Quick Verification Loop

Before opening a pull request, run the unified `moon` checks for your platform:

```sh
# Fast cross-platform checks (layout rules, unit tests with ASan/UBSan, JS syntax, guest GLES drivers)
moon run vmia:check-quick

# Cross-compile all host targets (Linux, macOS arm64/Rosetta, Windows x64/ARM64, iOS, Wasm/Wasm-MT)
moon run vmia:build-all

# Host-specific live suites
moon run vmia:live-wasm-node vmia:live-wasm-aarch64-node vmia:live-wasm-mt-node   # Node.js Wasm (x86-64 / AArch64 / MT)
moon run vmia:live-macos                                                          # macOS Apple Silicon (shadow, hv, Rosetta)
```

## Self-hosted runners

Run `sh tests/release/check_host.sh` from a Linux x64 or Apple Silicon checkout to reproduce the host checks locally. Install the tools above plus Python 3.12+, Git and a native C toolchain. The Linux job also runs the full core unit suite.

Project runners use the default GitHub labels plus `vmia`. Register each runner separately with its own service account, installation directory and workspace. On shared machines limit CPU and memory and keep other projects' files and credentials inaccessible. Runners need outbound HTTPS access to GitHub and its artifact service.

| Runner labels | Repository variable | Purpose |
| --- | --- | --- |
| `self-hosted, Linux, X64, vmia` | Always required | Preflight, cross-builds and packaging |
| `self-hosted, Windows, X64, vmia` | `VMIA_WINDOWS_RUNNER=true` | Native smoke test with Windows PowerShell and the Linux job's artifacts |
| `self-hosted, macOS, ARM64, vmia` | `VMIA_MACOS_RUNNER=true` | Apple Silicon preflight, required for full releases |

The Windows smoke job extracts a preflight ZIP, checks its version, and exercises the default AppContainer in a background service session. It uses a packed fixture so no host directory permissions need to change. Manual runs also execute the Windows host tests and run BusyBox from a checksum-verified Alpine x86-64 image. The Linux staging host needs zip and Python 3.12+. See the [Windows recipe](docs/cookbook.md#windows-x64-with-the-default-appcontainer) for local reproduction.

The separate runtime workflow needs additional tools including Clang, Wine and Bash. Its platform probes default to Linux x64 and Windows x64. Set `VMIA_PROBE_LANES` to a JSON array of provisioned lanes when changing that matrix.

Persistent runners execute trusted pushes and manual runs only. Review the selected ref, including workflows and build scripts, before dispatching. Never run untrusted contributions on these machines. Before making the repository public, move untrusted builds to isolated disposable environments and review [GitHub's runner security guidance](https://docs.github.com/en/actions/reference/security/secure-use).

## Architecture & Coding Rules

Please read [AGENTS.md](AGENTS.md) before making code changes. In short:
- **Linux semantics belong in `runtime/core/` once**, never patched in a single host worker.
- **Layer boundaries** are enforced by `runtime/tools/check_layout.sh` (`moon run vmia:layout`).
- **All new `.c` files** must be registered in `runtime/sources.txt`.
- **Builds must be warning-free** under `-Wall -Wextra -Werror`.
- **Commit subjects**: `area: what changed` (include measurements in the body for performance changes).

## Security

Please do not report security vulnerabilities via public issues. See [SECURITY.md](SECURITY.md) for our threat model and private reporting instructions.
