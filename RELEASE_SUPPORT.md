# VMIA Alpha release support

## Before tagging a release

1. Check the [release preflight workflow](.github/workflows/release-preflight.yml) on the candidate commit. It runs on pushes to `main` and maintainer dispatches on `main`. Linux checks layout, the CLI, the download index, the native archive and the full core suite. The [Wasm SDK workflow](.github/workflows/wasm-sdk.yml) installs the SDK offline and runs an x86-64 ELF in Node.js in both threading modes. It can also run independently on the Linux host. When enabled, the Windows x64 runner executes a Linux ELF using the cross-built preflight ZIP. The service-session smoke test uses `--sandbox none` for the trusted counter. In Session 0 the Windows job skips Blender. Use an interactive Windows host for AppContainer validation.
2. Confirm the self-hosted Linux x64 and macOS ARM64 runners are online and labeled `vmia`. Set the repository variable `VMIA_MACOS_RUNNER=true` after provisioning the Apple Silicon host with Rosetta. Enable VMIA_LINUX_ARM64_RUNNER and VMIA_WINDOWS_ARM64_RUNNER only on provisioned ARM64 hosts. Full builds require both hosts even when daily preflight runs only on Linux and Windows.
3. Run the [release workflow](.github/workflows/release.yml) manually on `main`. Use the intended version label in the `tag` input. Verify that all required jobs pass and that the combined workflow artifact contains all seven platform archives, the SDK package and `SHA256SUMS.txt`. A manual run stops at the workflow artifact.
4. Before creating a native release tag, provision the [isolated publisher](.github/runner/README.md) with GitHub CLI and set `VMIA_RELEASE_RUNNER=true`. Without it the tag build stops at the host check. Never give a build host the `vmia-publish` label.

Run the same host checks locally with `sh tests/release/check_host.sh` on either release-tested host. It needs Moon 2.6.8, Zig 0.15.2, Python 3.12 or later, Node.js 22 or later and the host C toolchain. The SDK check also needs npm on PATH. The native archive test uses a compiled ELF fixture and a temporary state directory.

[Blender checks](CONTRIBUTING.md#blender-preflight) render a 96 × 64 frame on supported native runners, verify the pixels and require a clean exit. Linux x64 also checks Blender startup and dynamic loading across fork in both Wasm modules. Enable wasm_render on a manual preflight for the full Wasm render.

## Release-tested configurations

| Host | Guest | What the release check runs |
| --- | --- | --- |
| Linux x86-64 | Linux x86-64 | Shadow ELF execution, local checkpoint and restore |
| Apple Silicon macOS | Linux AArch64 | Shadow ELF execution, local checkpoint and restore |

Each check extracts the published archive, verifies `vmia --version` against its version label and Git commit, and checks that a Linux ELF counter continues from the checkpoint. The macOS check also verifies the executable and worker bundle signatures. Native binaries report `vmia VERSION (COMMIT)`. Unstamped developer builds report `vmia dev (unknown)`.

Linux AArch64, macOS Rosetta, Windows x64 and ARM64, and the WebAssembly modules are preview archives checked for contents and build metadata. They have separate development tests where noted in the [capability matrix](tests/matrix/CAPABILITY_MATRIX.md). Apple Hypervisor, cross-OS migration, browser integration, and physical iOS or ESP32 devices are outside the release acceptance check.

## Archives and checksums

Each archive includes a Quick Start, `BUILD-INFO`, the VMIA license, the security policy, [third-party notices](THIRD_PARTY_NOTICES.md), and the license texts of the bundled runtime components. The GitHub Release provides `SHA256SUMS.txt` for the archives. Packaged Quick Starts link to source documentation at the release tag. Dry-run bundles use their build commit when there is no matching tag. Published tags are prereleases during Alpha.

A new `vX.Y.Z` or prerelease tag on reviewed `main` history builds the archives, verifies the uploaded bytes on both runners, and publishes an Alpha prerelease only after verification passes. A manual release workflow dispatch exercises the same build and verification steps and uploads workflow artifacts.

### JavaScript SDK

The npm tarball `vmia-runtime.tar.gz` ships beside `vmia-wasm.tar.gz`. Install it with
`npm install ./vmia-runtime.tar.gz`. Both use the same build and commit. A tag such as
`v0.1.0-alpha.5` produces version `0.1.0-alpha.5`. Use a semantic version for release tags.
Development builds use a private version derived from the commit. The workflow never
publishes to the npm registry.

### Optional wisp.me downloads

Set the repository variable `VMIA_WISP_MIRROR=true` to mirror verified archives after the GitHub prerelease succeeds. A tag such as `v0.1.0` puts them under `https://wisp.me/downloads/v0.1.0/`. The release job downloads each archive over its public URL and checks its bytes before publishing `SHA256SUMS.txt`. The Actions summary lists the public file links. A failed mirror job can be retried independently of GitHub publication. Published filenames are bound to their version tag. Use a new tag for a different build.

The wisp.me home page links to the [download index](https://wisp.me/downloads/). The index uses the most recently published checksum manifest in R2, so the version, package links, and SHA-256 hashes update as each verified release finishes uploading.

To enable the download service, create a private R2 bucket named `vmia-downloads` and deploy the Worker. It adds the link to the existing home page and serves the download index and archives.

```sh
npx wrangler r2 bucket create vmia-downloads
npx wrangler deploy --config runtime/embed/web/cloudflare/downloads/wrangler.jsonc
```

Create R2 S3 credentials with **Object Read & Write** access scoped to `vmia-downloads`. Set `WISP_R2_ACCOUNT_ID` as an Actions variable and store the access key ID and secret access key as `WISP_R2_ACCESS_KEY_ID` and `WISP_R2_SECRET_ACCESS_KEY`. The release job uses those credentials for object uploads. The Worker uses its R2 binding for public downloads.
