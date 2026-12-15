# VMIA Alpha release support

## Before tagging a release

1. Check the [release preflight workflow](.github/workflows/release-preflight.yml) on the candidate commit. It runs on pushes to `main` and maintainer dispatches on `main`. Linux checks layout, the CLI, the download index, the native archive and the full core suite. The [Wasm SDK workflow](.github/workflows/wasm-sdk.yml) installs the SDK offline and runs an x86-64 ELF in Node.js in both threading modes. It can also run independently on the Linux host. When enabled, the Windows x64 runner executes a Linux ELF using the cross-built preflight ZIP. The service-session smoke test uses `--sandbox none` for the trusted counter. In Session 0 the Windows job skips Blender. Use an interactive Windows host for AppContainer validation.
2. Confirm the self-hosted Linux x64 and Windows x64 runners are online and labeled `vmia`, and that `VMIA_WINDOWS_RUNNER=true`. The release builds every archive on the Linux runner and runs the Windows x64 archive on the Windows runner; without that runner the tag build stops at the host check. A macOS runner is optional: with `VMIA_MACOS_RUNNER=true` the preflight also runs the Apple Silicon baseline. Enable VMIA_LINUX_ARM64_RUNNER and VMIA_WINDOWS_ARM64_RUNNER only on provisioned ARM64 hosts.
3. Run the [release workflow](.github/workflows/release.yml) manually on `main`. Use the intended version label in the `tag` input. Verify that all required jobs pass and that the combined workflow artifact contains the six archives, the SDK package, `install.sh`, `install.ps1` and `SHA256SUMS.txt`. A manual run stops at the workflow artifact.
4. Give the release its section of [CHANGELOG.md](CHANGELOG.md): through the merge queue, rename `## [Unreleased]` to `## [X.Y.Z-PRE] - YYYY-MM-DD` and put a new, empty `## [Unreleased]` above it. The release workflow publishes that section as the release's notes and refuses to start without it (`runtime/tools/changelog.py`).
5. Tag that commit of `main` and push the tag (`git tag vX.Y.Z-PRE COMMIT && git push origin vX.Y.Z-PRE`). The GitHub Release is created by a job on a GitHub-hosted runner that checks out nothing and holds only `GITHUB_TOKEN` with `contents: write`; no publisher machine is needed. Under the repository's Actions settings, allow GitHub-hosted runners for this repository and keep the default token read-only: the job asks for write access itself. After the Release, the same run mirrors the archives to wisp.me (below) and deploys play.wisp.me from the tag (below).
6. Check the `macos-cross` job of the candidate's push to `main` (the [suites](.github/workflows/suites.yml) that [runtime](.github/workflows/runtime.yml) runs): the Linux runner builds the macOS archive (one universal `vmia`) and the x86-64 snapshots it restores (`tests/release/macos_fixtures.sh`), and GitHub's hosted Apple Silicon runners (`macos-15`, `macos-26`, with Rosetta) and Intel runners (`macos-15-intel`, `macos-26-intel`) each run `tests/release/macos_cross.sh` on them, and put their summaries in the jobs' summaries. The release workflow runs the same script on the release's own archive (`verify-macos`) before it publishes. All run in VMs on GitHub's runners, not on a physical Mac with a user's own setup (a browser download's quarantine, another macOS version); on such a Mac, `sh tests/release/macos_cross.sh vmia-macos-arm64.tar.gz vmia-macos-check.tar.gz` with the archive and the release run's `macos-check` artifact takes a few minutes and needs no checkout or Xcode.

Run the same host checks locally with `sh tests/release/check_host.sh` on either release-tested host. It needs Moon 2.6.8, Zig 0.15.2, Python 3.12 or later, Node.js 22 or later and the host C toolchain. The SDK check also needs npm on PATH. The native archive test uses a compiled ELF fixture and a temporary state directory.

[Blender checks](tests/release/blender.sh) render a 96 × 64 frame on supported native runners, verify the pixels and require a clean exit. Linux x64 also checks Blender startup and dynamic loading across fork in both Wasm modules. Enable `wasm_render` on a manual preflight for the full Wasm render.

## Release-tested configurations

| Host | Guest | What the release check runs |
| --- | --- | --- |
| Linux x86-64 | Linux x86-64 | Shadow ELF execution, local checkpoint and restore |
| Windows x64 | Linux x86-64 | A Linux ELF counter with `--sandbox none` in a service session (Session 0), so not the default AppContainer sandbox; the installer |
| macOS arm64, VMs on GitHub's hosted runners (`macos-15`, `macos-26`) | Linux AArch64; Linux x86-64 under Rosetta | `tests/release/macos_cross.sh`: the universal `vmia` and the signatures of both its slices, busybox in Alpine, a snapshot and restore of each; x86-64 snapshots taken by the browser page's code path and by the Linux vmia (its default `x86-64-v3-crypto`), restored; the guest's XSAVE family, which the x86_64 slice emulates under Rosetta; which slice ran (an x86-64 guest's process is translated, an AArch64 one's is not) |
| macOS x86-64 (Intel), VMs on GitHub's hosted runners (`macos-15-intel`, `macos-26-intel`) | Linux x86-64 | The same script: the x86_64 slice, natively; an AArch64 program refused; the same x86-64 steps and restores |

Each check extracts the uploaded archive and verifies `vmia --version` against its version label and Git commit. On Linux a Linux ELF counter continues from a checkpoint; on Windows the counter runs to its end. Both runners install their archive with the one-line installer from the release directory. Native binaries report `vmia VERSION (COMMIT)`. Unstamped developer builds report `vmia dev (unknown)`.

Besides the release check, every push to `main` runs the Windows x64 worker on the same real Windows machine (the `windows` job of the suites): the guest smoke test (`tests/windows/native_smoke.py`) and migration between Linux, Windows and WebAssembly (`tests/migrate/across.py`). That machine's runner is a service in Session 0, so those runs use the engine-test build (`vmia-engine-test.exe`), which runs without the AppContainer as `--sandbox none` does. The default AppContainer path that users get is not exercised by CI; wine is no longer used in CI.

The macOS archive (`vmia-macos-arm64.tar.gz`, the name it has always had) is cross-built on Linux with zig and signed ad hoc with rcodesign (`runtime/refactor/51-release.md`). Its `vmia` is one universal executable: an arm64 slice and an x86_64 slice, each signed alone and then joined by `runtime/tools/macho_fat.py`, with `ELFRuntimeWorker.app` (the arm64 worker) beside it. On Apple Silicon the arm64 slice runs AArch64 guests and, for an x86-64 program or snapshot (the browser page's are x86-64), starts its own x86_64 slice, which Rosetta runs; without Rosetta `vmia` says to run `softwareupdate --install-rosetta --agree-to-license`. On an Intel Mac the x86_64 slice runs natively, x86-64 guests only. It needs macOS 15 or later (its build's minimum). Every push to `main` and every release runs the archive on GitHub's hosted runners, Apple Silicon (`macos-15`, `macos-26`) and Intel (`macos-15-intel`, `macos-26-intel`) (`tests/release/macos_cross.sh`, above). Rosetta does not tell the x86_64 slice what it runs (CPUID hides AVX, AVX2, FMA and more) and runs no XSAVE family on macOS 15 and no XSAVEOPT on macOS 26: the slice records what Rosetta executes and emulates the guest's XSAVE family itself (`runtime/refactor/06-hosts.md` section 6.4.7). On `macos-15`, AArch64 guests and the restores of the browser page's and the Linux default's snapshots have passed; the Intel runners and some steps are still being fixed, and the Intel claim rests on the `macos-15-intel` and `macos-26-intel` runners alone. Those runners are VMs, not physical Macs: a user's own Mac (Gatekeeper's quarantine, other macOS versions, no Rosetta) is not what they check. The development suites run on an M1 Max with Xcode builds, by hand; every push and pull request also compiles the macOS vmia with Xcode on `macos-15` (the `macos-xcode` job of [ci](.github/workflows/ci.yml): compile only). It has no window (`--gui` takes only `--gui=headless`) and no GPU (`--gpu`); both say "not in this build".

Linux AArch64, Windows ARM64, and the WebAssembly modules are preview archives checked for contents and build metadata. They have separate development tests where noted in the [capability matrix](tests/matrix/CAPABILITY_MATRIX.md). Apple Hypervisor, cross-OS migration, browser integration, and physical iOS or ESP32 devices are outside the release acceptance check.

## Installing

```sh
curl -fsSL https://play.wisp.me/install.sh | sh        # Linux and macOS
irm https://play.wisp.me/install.ps1 | iex              # Windows
```

The installers are the repository's `install.sh` and `install.ps1`, served by the browser page's site and attached to each Release. They find the newest release from the redirect of [`https://github.com/beordle/vmia/releases/latest`](https://github.com/beordle/vmia/releases/latest) (not the GitHub API, which allows 60 unauthenticated requests an hour per address), or take `--version TAG` (`-Version TAG`). They download this machine's archive and `SHA256SUMS.txt` from the wisp.me mirror (below), falling back to the GitHub Release, refuse an archive that does not match its line in `SHA256SUMS.txt`, and install without root or administrator rights: `install.sh` into `~/.local/lib/vmia` with `~/.local/bin/vmia` linked to it (`--prefix DIR`), `install.ps1` into `%LOCALAPPDATA%\Programs\vmia`, added to the user's PATH (`-InstallDir`, `-NoPath`). They end by printing the next command with the full path; `install.sh` also prints the line that puts the directory on PATH when it is not there. They send nothing anywhere but the downloads. `--from DIR` and `--dry-run` (`-From`, `-DryRun`) test them against a local release directory. Each script is one function (`main`) or script block called on its last line, so a download cut short runs nothing, and `irm | iex` leaves no variables or preferences in the caller's session.

The releases come from the GitHub repository [beordle/vmia](https://github.com/beordle/vmia), named once at the top of each script; `--repo OWNER/REPO` (`-Repo`) takes another repository's releases, and anything that is not `OWNER/REPO` is refused before any download. A rename of the repository changes `install.sh`, `install.ps1`, `runtime/embed/package.json` (`repository.url`), `runtime/tools/release_artifact.sh` (`source_docs`), `tests/release/verify_archive.py`, the browser page's banner link (`runtime/embed/web/page.mjs`, `REPO_URL`), the npm trusted publisher below, and `.github/CODEOWNERS`.

## Archives and checksums

Each archive includes a Quick Start, `BUILD-INFO`, the VMIA license, the security policy, [third-party notices](THIRD_PARTY_NOTICES.md), and the license texts of the bundled runtime components. The GitHub Release provides `SHA256SUMS.txt` for the archives. Packaged Quick Starts link to source documentation at the release tag. Dry-run bundles use their build commit when there is no matching tag. Each release is published as GitHub's latest release, titled "TAG (Alpha)", not as a prerelease: GitHub's `/releases/latest` redirect, which the installers read, skips prereleases.

A new `vX.Y.Z` or prerelease tag on reviewed `main` history builds the archives, verifies the uploaded bytes on the Linux and Windows runners, and publishes an Alpha release only after verification passes. A manual release workflow dispatch exercises the same build and verification steps and uploads workflow artifacts.

### Nightly

Each night (02:41 UTC) the release workflow builds `main`'s newest commit, but only when the runtime suites (`runtime.yml`, run by its push to `main`) passed on that very commit and the nightly is not that commit already. It verifies it as a release and publishes it as the GitHub prerelease `nightly`: the tag `nightly` moves to the commit and the release is made again. It is never marked latest, and GitHub's `/releases/latest` skips prereleases, so a default install never gets it; `install.sh --version nightly` (`install.ps1 -Version nightly`) installs it, from GitHub only (the wisp.me mirror keeps release tags alone). Its `vmia --version` is `vmia nightly (COMMIT)` and its notes are the commit's `[Unreleased]` section. A manual run of the release workflow on `main` with `nightly` checked does the same at once. If repository rules protect every tag, let GitHub Actions update `nightly`.

### JavaScript SDK

The npm tarball `vmia-runtime.tar.gz` ships beside `vmia-wasm.tar.gz`. Install it with
`npm install ./vmia-runtime.tar.gz`. Both use the same build and commit. A tag such as
`v0.1.0-alpha.5` produces version `0.1.0-alpha.5`. Use a semantic version for release tags.
Development builds use a private version derived from the commit. The release workflow never
publishes to the npm registry; `npm-publish.yml` does, for an `npm/vX.Y.Z-alpha.N` tag on a commit
that already carries the native release tag `vX.Y.Z-alpha.N`, so every npm version is the
WebAssembly build of a GitHub Release. It publishes to the `alpha` dist-tag through npm's trusted
publishing (OIDC), with no npm token stored in GitHub.

On npmjs.com, once:

1. Create the `vmia` organization (the `@vmia` scope) under the maintainer's account, with
   two-factor authentication.
2. Publish the first version of `@vmia/runtime` by hand if the package does not exist yet
   (`npm publish ./vmia-runtime.tar.gz --access public --tag alpha` from a Release), since a
   trusted publisher is configured on an existing package.
3. In the package's settings, add a trusted publisher: GitHub Actions, organization or user
   `beordle`, repository `vmia`, workflow filename `npm-publish.yml`, no environment.
   `package.json`'s `repository.url` must name the same repository, and `npm-publish.yml` checks it.
4. Under publishing access, choose "Require two-factor authentication and disallow tokens".

### Optional wisp.me downloads

Set the repository variable `VMIA_WISP_MIRROR=true` to mirror verified archives after the GitHub release succeeds. The job runs on a GitHub-hosted runner (the AWS CLI is preinstalled there) with only `publish.sh` checked out; no `vmia-publish` machine and no `VMIA_RELEASE_RUNNER` variable are needed any more. Release tags only: the nightly is not mirrored. When the mirror lacks a version, or holds only part of it, the installers take it from the GitHub Release and check it against the Release's `SHA256SUMS.txt`. The installers try the mirror first. A tag such as `v0.1.0` puts them under `https://wisp.me/downloads/v0.1.0/`. The release job downloads each archive over its public URL and checks its bytes before publishing `SHA256SUMS.txt`. The Actions summary lists the public file links. A failed mirror job can be retried independently of GitHub publication. Published filenames are bound to their version tag. Use a new tag for a different build.

The wisp.me home page links to the [download index](https://wisp.me/downloads/). The index uses the most recently published checksum manifest in R2, so the version, package links, and SHA-256 hashes update as each verified release finishes uploading.

To enable the download service, create a private R2 bucket named `vmia-downloads` and deploy the Worker. It adds the link to the existing home page and serves the download index and archives.

```sh
npx wrangler r2 bucket create vmia-downloads
npx wrangler deploy --config runtime/embed/web/cloudflare/downloads/wrangler.jsonc
```

Create R2 S3 credentials with **Object Read & Write** access scoped to `vmia-downloads`. Set `WISP_R2_ACCOUNT_ID` as an Actions variable and store the access key ID and secret access key as `WISP_R2_ACCESS_KEY_ID` and `WISP_R2_SECRET_ACCESS_KEY`. The release job uses those credentials for object uploads. The Worker uses its R2 binding for public downloads.

### play.wisp.me follows the release tags

The browser page and the installers it serves are deployed from release tags only (`.github/workflows/site.yml`; `runtime/refactor/51-release.md`, section 4.3): the release workflow builds the page from the tag on the Linux runner after the GitHub Release is published, then a GitHub-hosted job deploys it with `runtime/embed/web/cloudflare/deploy.sh` to `play.wisp.me` and `snap.wisp.me` and reads `install.sh` and `install.ps1` back. A push to `main` never deploys the site. To deploy a published tag again (or go back to an earlier one), run the `site` workflow manually on `main` with that tag.

Once, before the first tagged deploy:

1. Create a Cloudflare API token for the account that holds wisp.me, with what `wrangler deploy` of `runtime/embed/web/cloudflare/wrangler.jsonc` needs (the "Edit Cloudflare Workers" template, limited to that account and the `wisp.me` zone, covers Workers scripts, R2 and custom domains), and store it as the Actions secret `WISP_CLOUDFLARE_API_TOKEN` (in the repository, or in the `play.wisp.me` environment, which the deploy job names). The account ID is the variable `WISP_R2_ACCOUNT_ID` the mirror already uses.
2. Optionally give the `play.wisp.me` environment protection rules (required reviewer, deployments from `v*` tags only).

Without the secret the deploy job fails and says so; the GitHub Release is already published by then.
