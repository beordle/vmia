# CI runner policy

These services share machines with other projects. Only reviewed code may run here.
The repository (beordle/vmia) is public; its self-hosted runners still take only the
maintainer's jobs. Workflow conditions and the service hooks check the repository ID, original
maintainer ID, rerun operator, event, ref and calling workflow. Changing the owner or
repository requires reviewing both layers. A skipped job is no evidence of a passing test.

| Event | Allowed work |
| --- | --- |
| Push to `main` | Release preflight and runtime checks if enabled |
| Manual dispatch on `main` | Preflight, SDK, runtime, a release dry run or the performance matrix (`perf.yml`) |
| Schedule on `main` | The nightly performance matrix (`perf.yml`, runtime/refactor/55-perf-matrix.md) |
| New `vX.Y.Z` or prerelease tag | Full build and native release |
| New `npm/vX.Y.Z-alpha.N` tag | SDK build and npm alpha publication |

Tag workflows check ancestry against `main` before running the build. GitHub takes
the workflow definition from the tagged commit, so tag only reviewed commits that
include the current safeguards. Never rerun a historical workflow to bypass these rules.

## Provision and verify

- Register each runner at repository scope with a unique unprivileged account.
  Keep fork workflows disabled, default token permissions read-only and workflow
  approval of PRs disabled. Allow only GitHub-owned actions and local code. Pin
  remote actions to reviewed full commit SHAs and disable checkout credential persistence.
- With the VMIA service idle, install a reviewed copy of the
  [job-start hook](https://docs.github.com/en/actions/how-tos/manage-runners/self-hosted-runners/run-scripts)
  outside the checkout. Do this as the host administrator, never from CI.
  On Linux install `guard.sh` root-owned at `/etc/vmia-ci/guard.sh` with mode 0755.
  Adapt the writable and denied paths in `service.conf` to the host, install it as
  a systemd drop-in for this runner alone, reload systemd and restart that unit.
  Keep the runner home, tools and workspace inside its private directory.
- On Windows install `guard.ps1` in an administrator-owned directory. Give the
  service account read and execute access only. Append
  `ACTIONS_RUNNER_HOOK_JOB_STARTED=<absolute path to guard.ps1>` to the service's
  Environment multi-string, preserving other values, then restart just that service.
  Do not set the hook machine-wide. Review ACLs on every shared host.
- Run `python3 tests/release/runner_policy.py` on Linux or `python tests/release/runner_policy.py`
  on Windows. Compare installed file hashes to the reviewed copies. Dispatch
  preflight on `main` and verify the hook ran on each host before project steps.
  Recheck after a runner upgrade. Install equivalent protections before enabling macOS.
- No project runner holds a write credential. The GitHub release job runs on a
  GitHub-hosted runner without a checkout, with `contents: write` as its only
  permission; the npm publish job uses its GitHub-hosted OIDC flow the same way
  (runtime/refactor/51-release.md, section 4). Only the optional wisp.me mirror
  needs a separate clean VM with the `vmia-publish` label and R2 credentials:
  restrict it to reviewed release tags, destroy it after the job, and install
  GNU coreutils, AWS CLI and curl. Never give a build host that label.

## In a public repository

Hooks limit accidental assignments. They cannot isolate a persistent host from
untrusted workflows or undo changes to a runner account. Follow
[GitHub's security guidance](https://docs.github.com/en/actions/reference/security/secure-use).

- The runners stay persistent and shared; what keeps others' code off them is the
  two layers above: every self-hosted job's condition names this repository and the
  maintainer, and the hook admits only pushes to `main`, dispatches on `main`, `perf.yml`'s
  schedule on `main`, the maintainer's pull requests into `main` from a branch of this repository and the merge
  queue's candidates (`runtime.yml` only), and new release tags (`guard.sh`, `guard.ps1`;
  `tests/release/runner_policy.py`). A pull request from a fork never reaches them: the
  hook refuses it, and its changes run here only after the maintainer has read them and
  moved them to a branch of this repository (`runtime/refactor/53-merge-queue.md`).
- Everyone else's pull requests and pushes are checked on GitHub's hosted runners
  (`.github/workflows/ci.yml`), which hold no secret and only `contents: read`: the checks
  whose result depends on the machine (E, X and L in shards, and an ARM64 set) and the quick
  ones a fork must not skip (A and the builds for every host), while the rest (V, sanitizers,
  external suites, Windows, migration) run here only (`runtime/refactor/53-merge-queue.md`, section 6). Their caches
  are saved by the daily run on `main` alone; a pull request's run only reads them. The
  macOS archive runs on GitHub's hosted Apple Silicon runner the same way (`suites.yml`'s
  `macos-cross`, `release.yml`'s `verify-macos`), after a job of these runners built it:
  pushes to `main`, dispatches and release tags only.
- Protect `main`, release tags and CI configuration with repository rules. Require
  review for workflow changes and approval for all outside collaborators when
  available. CODEOWNERS alone does not enforce review.
- Review old runs, logs, artifacts and caches: they became public with the repository.
