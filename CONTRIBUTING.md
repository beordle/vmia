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

Build runners use the default GitHub labels plus `vmia`. Register each runner separately with its own service account, installation directory and workspace. On shared machines limit CPU and memory and keep other projects' files and credentials inaccessible. Runners need outbound HTTPS access to GitHub and its artifact service.

| Runner labels | Repository variable | Purpose |
| --- | --- | --- |
| `self-hosted, Linux, X64, vmia` | Always required | Preflight, Blender, both Wasm modules, cross-builds and packaging |
| `self-hosted, Windows, X64, vmia` | `VMIA_WINDOWS_RUNNER=true` | Native smoke test with Windows PowerShell and the Linux job's artifacts |
| `self-hosted, macOS, ARM64, vmia` | `VMIA_MACOS_RUNNER=true` | Optional Apple Silicon and Rosetta preflight (releases check the macOS archive on GitHub's hosted macOS runners) |
| `self-hosted, Linux, ARM64, vmia` | `VMIA_LINUX_ARM64_RUNNER=true` | Build and render with the Linux ARM64 archive |
| `self-hosted, Windows, ARM64, vmia` | `VMIA_WINDOWS_ARM64_RUNNER=true` | Render with the staged ARM64 ZIP in Windows PowerShell |

The Windows x64 job extracts the verified ZIP and runs the checked-in counter with `--sandbox none`. Only the fixed counter may run unsandboxed. In Session 0 the job skips Blender because AppContainer requires an interactive desktop. Use an isolated interactive Windows runner for the Blender check. The Linux staging host needs zip and Python 3.12 or later.

### Blender preflight

Each enabled native target renders the same [Blender scene](docs/blender/scene.py) with Cycles on the CPU. The Apple Silicon runner also needs Rosetta to run the x86-64 archive. On first use, each target installs Alpine and `blender-headless` under `RUNNER_TOOL_CACHE` (about 550 MiB per installation). Later runs reuse the installation with a freshly built CLI. Rendering runs with guest networking disabled. The test decodes a new 96 × 64 PNG, compares the center and corner pixels and requires exit code 0, catching crashes after the file was saved.

The Linux x64 job also exports its Alpine installation for Node.js. Both `vmia.wasm` and `vmia-mt.wasm` load 160 extra shared libraries, fork, load another library in the child and run Blender's version command. Each preflight also checks that faulting loads and stores preserve guest flags, compares both Wasm back ends with the IR interpreter and verifies a shared counter across four guest threads in Wasm-MT. To include the longer Cycles render and pixel checks in both modules, enable `wasm_render` in a manual preflight or set `WASM_RENDER=true` when running `blender_wasm.sh` locally.

To repeat the checks locally, point the scripts at the extracted archives. Use a separate cache directory for each native target. Run the last two commands on Linux x64.

```sh
export VMIA_PREFLIGHT_OUT="$(mktemp -d)"
export VMIA_HOME="$VMIA_PREFLIGHT_OUT/alpine"
sh tests/release/preflight.sh
case "$(uname -s)" in
    Darwin) cli=vmia-macos-arm64 ;;
    Linux) cli=vmia-linux-x86_64 ;;
esac
sh tests/release/blender.sh "$VMIA_PREFLIGHT_OUT/$cli/vmia"
sh tests/release/preflight.sh wasm
sh tests/release/blender_wasm.sh "$VMIA_PREFLIGHT_OUT/$cli/vmia" "$VMIA_PREFLIGHT_OUT/vmia-wasm"
```

In the staged Windows directory, extract the matching ZIP and run `./windows_blender.ps1 -CacheRoot "$env:TEMP/vmia-blender-test"` in Windows PowerShell. Append `-Architecture arm64` on Windows ARM64.

The separate runtime workflow needs additional tools including Clang, Wine and Bash. Its platform probes default to Linux x64 and Windows x64. Set `VMIA_PROBE_LANES` to a JSON array of provisioned lanes when changing that matrix.

Only the maintainer's merge-queue candidates, pushes to `main`, dispatches on `main`, the nightly schedule on `main` and release tags run on the project's own runners. Pull requests, forks' included, are checked by `.github/workflows/ci.yml` on GitHub's hosted runners and never reach the project's runners. See the [runner policy](.github/runner/README.md) for setup and tests.

## Releases

Only the maintainer cuts releases, from `main` once its suites are green; the steps are in [RELEASE_SUPPORT.md](RELEASE_SUPPORT.md) and the design in [runtime/refactor/51-release.md](runtime/refactor/51-release.md) (sections 4 and 5.1). In short:

- **Changelog.** A pull request with a user-visible change adds a line to the `[Unreleased]` section of [CHANGELOG.md](CHANGELOG.md). Before a tag, that section becomes the version's (`## [X.Y.Z-PRE] - DATE`); the release workflow publishes it as the notes and refuses a tag without one.
- **Tag.** Pushing `vX.Y.Z-PRE` on a commit of `main` builds, verifies and publishes the GitHub Release (latest), mirrors it to wisp.me/downloads, and deploys play.wisp.me and its installers from the same tag. What users install follows tags, not `main`.
- **Nightly.** Each night `main`'s newest commit whose suites passed is published as the prerelease `nightly` (`install.sh --version nightly`); default installs never get it.

## Architecture & Coding Rules

Please read [AGENTS.md](AGENTS.md) before making code changes. In short:
- **Linux semantics belong in `runtime/core/` once**, never patched in a single host worker.
- **Layer boundaries** are enforced by `runtime/tools/check_layout.sh` (`moon run vmia:layout`).
- **All new `.c` files** must be registered in `runtime/sources.txt`.
- **Builds must be warning-free** under `-Wall -Wextra -Werror`.
- **Commit subjects**: `area: what changed` (include measurements in the body for performance changes).

## Security

Please do not report security vulnerabilities via public issues. See [SECURITY.md](SECURITY.md) for our threat model and private reporting instructions.
