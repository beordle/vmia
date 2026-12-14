# Private CI runner policy

These services share machines with other projects. Only reviewed code may run here.
Workflow conditions and the service hooks check the private repository ID, original
maintainer ID, rerun operator, event, ref and calling workflow. Changing the owner or
repository requires reviewing both layers. A skipped job is no evidence of a passing test.

| Event | Allowed work |
| --- | --- |
| Push to `main` | Release preflight and runtime checks if enabled |
| Manual dispatch on `main` | Preflight, SDK, runtime or a release dry run |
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

## Before changing visibility

Hooks limit accidental assignments. They cannot isolate a persistent host from
untrusted workflows or undo changes to a runner account. Follow
[GitHub's security guidance](https://docs.github.com/en/actions/reference/security/secure-use).

1. Disable Actions, drain jobs and deregister all persistent runners from this
   repository while it is still private. Keep shared builders in a separate private
   repository if needed. Review old runs, logs, artifacts, caches and credentials.
2. Protect `main`, release tags and CI configuration with repository rules. Require
   review for workflow changes and approval for all outside collaborators when
   available. CODEOWNERS alone does not enforce review.
3. Provision isolated single-job VMs without shared disks, private network access,
   cloud metadata access or publishing credentials. Destroy the VM after every job.
   Test the new workflow routing before enabling public CI. The current private
   checks deliberately stop scheduling jobs when the repository becomes public.
