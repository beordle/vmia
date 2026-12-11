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

## Architecture & Coding Rules

Please read [AGENTS.md](AGENTS.md) before making code changes. In short:
- **Linux semantics belong in `runtime/core/` once**, never patched in a single host worker.
- **Layer boundaries** are enforced by `runtime/tools/check_layout.sh` (`moon run vmia:layout`).
- **All new `.c` files** must be registered in `runtime/sources.txt`.
- **Builds must be warning-free** under `-Wall -Wextra -Werror`.
- **Commit subjects**: `area: what changed` (include measurements in the body for performance changes).

## Security

Please do not report security vulnerabilities via public issues. See [SECURITY.md](SECURITY.md) for our threat model and private reporting instructions.
