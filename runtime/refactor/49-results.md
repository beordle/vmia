# 49. Capability results: records, history, regressions, generated tables

The capability tables used to be written by hand (`tests/matrix/CAPABILITY_MATRIX.md`) or
generated from a CI cache that was refreshed now and then (`tests/elf-runtime/BASELINE.md`), and
both drifted from what the tests showed. As wpt.fyi, Go's build dashboard and test.winehq.org do,
the tables are now generated from the results of the tests, the results of every commit of `main`
are kept, and a capability that passed on a cell and fails at the next commit with results there
fails CI.

Code: `tests/results/results.py` (its unit tests: `tests/results/test_results.py`, run by check A).

## 1. The record

One record per (commit, cell, capability):

| Field | Meaning |
| --- | --- |
| commit | the full commit ID of `main` the probes ran on (`provenance.py`: a checkout with changes records `-`, which is never published) |
| date | when the cell's probes finished (UTC) |
| cell | where it ran: a platform of `baseline.py` (`linux-worker-x86_64`, `windows-x64`, `wasm-node-x86_64`, ...) |
| capability | an id of `baseline.py`'s `CAPABILITIES` (an alias of `ALIASES` is mapped to it; an id it does not list is kept, and shown after the listed ones) |
| verdict | `pass`, `fail`, `skip` (the probe could not run this time, and says why), `n/a` (the cell cannot run it at all, and says why) |
| reason | one line, for all but a pass: the probe's `detail`, without the checkout's own path, at most 240 characters |
| seconds | how long the probe took, when the report says |

The records are made from the JSON reports the probes already write (`baseline_probe.py run`,
`suite.py --json`), with `baseline.py`'s list of capabilities, aliases and `report_platform`: the
data model is baseline.py's, with a commit per record instead of a cache of the last outcome per
lane. When a cell reports a capability twice, the worse verdict stands (fail over pass over skip
over n/a).

A file of records is tab-separated text: a header `# cell CELL COMMIT DATE` per cell, then its lines
`cell capability verdict reason seconds`, sorted. One format serves a run (every cell of one commit)
and `latest.tsv` (each cell's newest run).

## 2. Cells

| Cell | Where | In CI |
| --- | --- | --- |
| `linux-native-x86_64` | the probes without vmia on the Linux runner: the oracle | each push to main |
| `linux-worker-x86_64` | the Linux vmia on the Linux runner | each push to main |
| `windows-x64` | `vmia-engine-test.exe` on the real Windows runner | each push to main |
| `wasm-node-x86_64` | `vmia.wasm` in Node on the Linux runner | each push to main |
| `macos-arm64`, `macos-rosetta` | a Mac | when a macOS runner reports (`vars.VMIA_PROBE_LANES`); "no recent result" until then |
| `windows-crossover`, `linux-*-aarch64`, `windows-arm64` | CrossOver (Wine) on a Mac, arm64 machines | historical: shown only with a recent result |

The Windows runner is a service in Session 0, where `vmia.exe` cannot make its AppContainer: every
probe failed with `launch worker (0xcb)`. The lane runs the engine-test build instead, as
`suites.yml`'s smoke test does (`baseline_probe.py run --engine-test`), and records the
AppContainer boundary probe as `skip` with that reason.

The WebAssembly lane (`baseline_probe.py run --platform wasm-node-x86_64 --worker vmia.wasm`) runs
the same x86-64 fixtures, packed once into a root (`/probe/*.elf`, `/entries` for the directory
probe, `/tmp`) handed to `runtime/embed/js/node.mjs` as an image. What it cannot run at all is
`n/a` with the reason (`WASM_NOT_APPLICABLE`: host serial ports, a host process sharing the guest's
files, the host boundary); everything else runs and passes or fails. Run here (Linux x86-64, Node
22, 4 CPUs) the lane takes about a minute.

## 3. History: the `results` branch

An orphan branch of result data only, never merged into `main`:

```
index.tsv              commit, date, cells: one line per commit, in the order published
latest.tsv             each cell's newest records (what the next comparison reads)
runs/AB/COMMIT.tsv     every cell of one commit
BASELINE.md, MATRIX.md the tables of latest.tsv
```

One file per commit, not one log: a commit's file is written once (a rerun of the same commit
replaces its cells in it), so concurrent writers touch different files and `index.tsv`'s one line,
and two commits compare with `results.py diff runs/../X.tsv runs/../Y.tsv` (or `git diff
--no-index`, the lines being sorted). A run is about 27 KB (three cells of ~125 records); git
stores consecutive runs as deltas of each other, so the branch's history grows by little per
commit. Nothing in CI reads `runs/`: comparing reads `latest.tsv` and `index.tsv` alone (a sparse,
blob-less checkout), so the cost of a run does not grow with the history.

## 4. Regressions

Each cell of the new run is compared with its newest earlier records (`latest.tsv`), whatever commit
they are of:

- passed before, fails now: a **regression**; listed in the job's summary, and the step fails;
- failed before, passes now: an improvement, listed;
- any other change of verdict (skip to fail, pass to n/a, ...), a capability no longer reported, a
  new capability that fails: listed, not a regression;
- a CI cell reported before and not now: **missing**, listed, not regressions; a cell that is not a
  CI cell (macOS) is noted as not reported;
- the oracle (native Linux) passing before and failing now is the machine's (a kernel setting, a
  flaky probe), listed apart and not a regression of vmia.

A rerun of a workflow compares the commit with its own earlier attempt (`latest.tsv` already has
it): a flaky probe shows as a regression there. What is flaky is for the flaky-failure list of
`check_build.sh` and CI, not for this comparison.

## 5. CI

`runtime.yml`, on each push to main (the runner guard admits only that, and dispatch on main):

1. `platform-probes` (`platform-baseline.yml`): the lanes of `vars.VMIA_PROBE_LANES` (default Linux
   and Windows; the Linux lane also runs the WebAssembly cell) upload `platform-results-*`;
   `suites.yml`'s Go jobs upload theirs.
2. `platform-baseline`, on the Linux runner, read-only: checks out `latest.tsv` and `index.tsv` of
   `results` (none before its first commit), `results.py collect` makes this commit's run from the
   artifacts, uploads it (`results-update`), then `results.py diff` writes the comparison to the
   job summary with the tables as they will be, and fails the job on a regression.
3. `results-publish`, on GitHub's own runner (`ubuntu-24.04`), the one job with `contents: write`:
   downloads the run, fetches `results` sparse and without blobs, `results.py publish`, commits
   `results: COMMIT` and pushes; one at a time (`concurrency: results-branch`), refetching and
   retrying when the push loses a race. It runs even when step 2 found a regression: the history
   records failures too.

Why the write is not on the project's runners: they are shared with other projects, and the
runner policy (`.github/runner/README.md`) keeps write access off them (the release's write job
runs on a separate VM). A GitHub-hosted job runs no job-start hook, so the guard is unchanged; it
is gated by the same repository, maintainer and ref conditions as every job, and runs main's own
`results.py`. This is the precedent of `npm-publish.yml`'s publication.

What the repository's owner must allow, once: the workflow's token may write contents (the job asks
for `contents: write`; an organization or enterprise policy can cap it to read), no ruleset or
branch protection refuses pushes to `results` by `github-actions[bot]`, and GitHub-hosted runners
are allowed (in a public repository their minutes are free); then the owner sets the repository variable
`VMIA_RESULTS_PUBLISH` to `true`, without which the job is skipped (2026-12: it was failing with no
runner, which made every run on main red). If any is refused, `results-publish` fails, nothing is
lost: `results-update` holds the run, and `results.py publish --store CHECKOUT run.tsv` in a
checkout of `results` appends it by hand.

## 6. The tables in the repository

`tests/elf-runtime/BASELINE.md` and the generated section of `tests/matrix/CAPABILITY_MATRIX.md`
are made from a checkout of `results`:

```sh
git worktree add /tmp/results results            # or: git fetch origin results
python3 tests/results/results.py render --store /tmp/results \
    --baseline tests/elf-runtime/BASELINE.md --matrix tests/matrix/CAPABILITY_MATRIX.md
```

Both say which commit they are from. A cell whose newest records are older than the last 50
commits of `index.tsv` has "no recent result". The matrix maps each of its rows to capabilities
(`MATRIX_ROWS`) and each column to a cell (`MATRIX_COLUMNS`); a row or a column no test reports for
is "unverified (no test)", and what was verified by hand is in the matrix's hand-written section,
not mixed into the table. The repository's copies are refreshed by hand (CI does not write to
`main`); the branch's own `BASELINE.md` is current at every commit.

## 7. Local use

```sh
python3 tests/elf-runtime/baseline_probe.py run --platform linux-worker-x86_64 --worker work/vmia \
    --fixtures work/fixtures --out work/after
python3 tests/results/results.py diff work/before work/after      # report directories or .tsv files
python3 tests/results/results.py collect --reports work/after --commit "$(git rev-parse HEAD)" -o run.tsv
python3 tests/results/results.py publish --store /tmp/results run.tsv
```

`diff` exits 1 on a regression; `collect` leaves out reports of another commit (an artifact of an
earlier run), and those of a checkout with changes unless `--accept-unrecorded`.

## 8. Not done, not verified

- The CI jobs above have not run: the WebAssembly lane, the Windows engine-test lane, the
  read-only comparison and `results-publish` were run here only by hand (the probes locally; the
  publication against a local bare repository). Whether the Windows runner passes the probes with
  the engine-test build is not known until it runs.
- The tables cover the probes' capabilities. Builds (checks A–G), the migration between Linux,
  WebAssembly and Windows (`suites.yml`'s `across`), GPU, audio, display, debugger and snapshot
  checks produce no records: the matrix says "unverified (no test)" for their rows until they do.
- No macOS runner reports: its cells have no recent result. The CrossOver lane still exists for a
  manual dispatch on a Mac, and its cell is historical.
- Flaky probes are not told apart (section 4).
