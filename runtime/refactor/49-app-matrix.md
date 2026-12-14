# The application matrix in CI: references, an unprivileged rootfs, limits

`tests/apps` (check T) runs real Alpine applications (Go, Java, sqlite, redis, nginx, PostgreSQL,
pip, npm, apk, gcc), each with a workload, under vmia and compares the answers with native ones.
Its findings are in 90-known-defects.md, "应用矩阵". `tests/apps/README.md` is how to run it.

Until now it ran only by hand, as root. Each run needed a chroot and a mount namespace for the
native comparator, a chroot again to build the rootfs with the rootfs's own apk, and cgroup v1
`pids` and `memory` for its limits. The project's CI runner has none of these. It is a systemd
service of an unprivileged user with `NoNewPrivileges`, `ProtectSystem=strict`,
`ProtectControlGroups`, an empty capability set, `RestrictSUIDSGID`, `UMask=0077` and
`TasksMax=2048` (`.github/runner/service.conf`). This design is how the check runs there without
losing what it checks.

## 1. The native answer is a committed reference

A workload's answer is its `RESULT` lines: counts, checksums and versions, never timings
(`guest/run.sh`). By construction they are the same natively and under vmia. So the native run
need not be repeated on every run of the matrix. It is a reference, made once by a maintainer, with
root, and committed:

- `tests/apps/reference/WORKLOAD.result`: the lines. Diffs are reviewable.
- `tests/apps/reference/reference.json`: what the reference is valid for (§2), when, at which
  commit, on which machine (CPU model, CPU count, kernel), and per workload the native status,
  wall time and failure signature.

`apps.py reference` (root) writes them. It runs each workload in a chroot of an overlay of the
rootfs, with an upper directory per run that is deleted after it: root's files would otherwise stay
in the rootfs (`/tmp/apps`, `/root/.npm`), and the vmia runs, as the CI user, could not remove or
write them. `apps.py run` compares with the references and needs no root.
`run --native` (root) keeps the old comparator: native runs on this machine, compared with those.

There are other ways to get a native run without root. A user namespace (`unshare -r`, then chroot
and a mount namespace inside it) works on the runner today, because Ubuntu's AppArmor restriction
on unprivileged user namespaces is off there. It was not chosen as the CI path. It depends on a
host setting that Ubuntu turns on by default and that the runner's administrator may turn on. It
also gives no oracle on the hosts of §5, Windows and WebAssembly, which have no native Linux at
all; references do.

**What a reference loses.** A native run in the same CI run would show a regression of the
host's network or of a mirror as `native failed` (n/a) instead of a failure under vmia. The network
workloads therefore probe their hosts before they run (§4). The ratio compares with a native time
from another run, maybe on another machine. The reference records which machine, and the matrix
says so; the ratio was indicative before and is indicative now.

## 2. A reference holds for one rootfs: the lock and its digest

The answers depend on the rootfs's exact contents: `java -version` prints the build, and
`apk.add`, pip and npm print versions. A reference made from one package set must never be
compared with another.

- `tests/apps/packages.lock` pins every package of the rootfs: name, version, repository and the
  SHA-256 of the `.apk` file, 106 packages for the base and `PACKAGES` with their dependencies.
  It also pins the sources the rootfs adds: Lua, and Go's source for the std tests, whose version
  follows the locked go.
- The **rootfs digest** is the SHA-256 of the recipe number, every lock line, and the guest
  sources of the programs built into the rootfs (`stress.go`, `Stress.java`). The rootfs
  (`apps/manifest.json`) and `reference.json` record it.
- `run` refuses to compare when the reference's digest is not the lock's. It exits with an error
  that names each package whose version differs (or the recipe), and says to make the references
  again or check out the lock they were made from.
- The files a run installs afresh (`run.sh`, `hello.go`, the pip and npm pins) are not part of the
  rootfs. Their own digest is recorded with the references. When it differs, the matrix's header
  says that a mismatch may be the script's. This is a note and not a refusal: most changes to
  `run.sh` do not change any answer, and those that do show up as a mismatch.

The network workloads pin what they fetch, so that their answers do not drift with PyPI and npm:
`guest/pip-constraints.txt` (the dependencies of `requests`) and `guest/npm/package-lock.json`
(`npm ci` of express 4.21.2, 70 packages). `apk.add` prints package names only.

## 3. The rootfs without root

The rootfs is built by apk running under vmia, a guest program like any other:

1. The pinned Alpine 3.21.3 minirootfs is unpacked into `CACHE/bootstrap` with Python's `tarfile`.
   It is only the place apk runs. Without root its owners are lost and a set-ID bit the host
   refuses is left out; neither matters to apk.
2. The locked `.apk` files are fetched into `CACHE/downloads/apk` and checked against the lock.
3. `vmia run --root bootstrap -v STAGING:/target -v APKS:/packages:ro apk add --root /target
   --initdb --no-network --repositories-file /dev/null /packages/*.apk`. apk checks each file's
   signature with Alpine's keys and resolves dependencies among the given files only, so no index
   is read and nothing but the lock can be installed. Afterwards the installed database
   (`lib/apk/db/installed`) must equal the lock, or the build fails, naming the differences.
4. The package scripts (`busybox --install`, the `postgres` user and group, triggers) run as the
   guest's root, through apk's chroot, which is vmia's. Owners other than the standard user and
   the set-ID and sticky bits are therefore vmia's records, `user.vmia.owner`
   (15-credentials.md section 4), never host privileges. This is what lets the build run under
   `RestrictSUIDSGID` and as any user. The worker's `umask(0)` gives files the modes in the
   package, whatever the service's `UMask`. `apps.py` sets its own umask to 022 for what it writes
   itself.
5. `/etc/apk/repositories` is written for the workloads' own apk (`apk.add`). Files the scripts
   left in `/dev` are removed: vmia shows its own `/dev` there, and the native comparator binds the
   host's.
6. The programs the workloads run are built in the new root under vmia: the Go stress program, the
   std test binaries (`go test -c -vet=off`) and the Java class (`javac -J-Xint`), one guest
   command per step so that a failure names its step. Before, they were built natively. Go and
   javac builds are reproducible, so a build under vmia gives the same binaries. Even if it did
   not, the reference and the matrix run the same files. Two flags keep setup out of two vmia
   defects that the workloads still meet (90-known-defects.md, "应用矩阵"): go vet once spun for
   good under vmia, and javac's JVM with its JIT died of SIGSEGV in three runs of five on the CI
   runner. The interpreter gives the same class file; `java.stress` still runs C2.

The reference's native runs use this same recipe: one digest. `reference` builds it in a cache of
its own, as root, so that root's files do not land in the CI user's cache. The package scripts'
owners are vmia's records there too (`/var/lib/postgresql` is `root:root` on the host), so natively
every file is the builder's, with the package's modes; the workloads that run as another user
chown their own directory, which is enough.

`apps.py lock` refreshes the lock. Under vmia, in the bootstrap, it runs `apk add --simulate` of the
base and `PACKAGES` into an empty database (the solver, as the real install would run it), then
`apk policy` to learn each package's repository. It fetches each file to record its digest.

**When a pinned version disappears.** Alpine's stable branches keep only the newest build of
each package on the mirror. After a security update, the old file is gone (the `go=1.23.9-r0` pin
of the old rootfs recipe was nearly in this state when this was written; `busybox`, `libcrypto3`
and `alpine-release` had moved on since). A cache that holds the files builds on; it is the CI
runner's tool cache. A machine without them fails in `rootfs` with
`NAME VERSION is no longer on the mirror`, the URL, and what to do. The remedy is one commit:
`apps.py lock` (no root), then `apps.py reference` (root), then a check of the diffs of
`packages.lock` and `reference/*.result`. A mirror of the locked files (an R2 bucket next to the
release mirror) would take the mirror out of the picture. It is not done: the cache and the
remedy cover the case for now.

## 4. Limits without cgroups

**The process tree.** `apps.py` makes itself a child subreaper (`PR_SET_CHILD_SUBREAPER`) before it
starts anything. Every process a run starts, including a daemon that double-forks out of its
parent, then stays below `apps.py` in the host's process tree. The worker's guest processes are
host processes. `/proc/PID/task/TID/children`, as `tests/linux/run.sh`'s `host_tree` reads it,
lists the whole run. When the workload's first process exits, or at its time limit, every
process left is sent `SIGSTOP` (so that none forks out of the tree meanwhile), then `SIGKILL`, and
reaped. `leftover_processes` records how many there were. Before, the cgroup gave the same answer.
A process group would not have done: guests call `setsid`.

**Time.** The native budget per workload, ×10 under vmia (×20 under wine), × `--timeout-scale`. As
before.

**Tasks.** `RLIMIT_NPROC` is the only unprivileged bound. It counts every task (thread) of the
user, so a run gets the user's current count plus 1024. The service's `TasksMax` (2048) bounds
the whole job above that. Root ignores `RLIMIT_NPROC`, so the native reference runs have no bound;
they run on a maintainer's machine. `peak_tasks` (sampled every 0.5 s) records what a run used.

**Memory: not bounded.** cgroups are read-only to the service (`ProtectControlGroups`). The
address-space limits (`RLIMIT_AS`, `RLIMIT_DATA`) would refuse the JVM's, Go's and vmia's own large
reservations long before any real use. `max_rss_mib`, the largest resident set of a run's
processes from `wait4`, records what a run used. A workload that ran away with memory would meet
the machine's limits, not the matrix's.

**Not enforced either**: CPU time (a run is `nice 10`; the wall-time budget bounds it) and disk (a
run writes the rootfs's `/tmp/apps` and its own `HOME` there, removed by the next run of the same
workload).

**The network.** `pip.*`, `apk.add` and `node.npm` need PyPI, the Alpine mirror and the npm
registry. Before each of them runs, the host opens a TLS connection to each host it needs. If one
cannot be reached, the workload is not run and is n/a (`network: HOST: error`), named in the
check's verdict. If they can be reached and the workload fails under vmia, it is a failure. Before,
a native run in the same run made the same distinction.

**One run per cache.** Runs share the cache's rootfs (they write `/tmp/apps` in it), so `apps.py`
holds an exclusive `flock` on `CACHE/lock` for a whole command.

## 5. CI

`suites.yml` has an `apps` job (input `apps`, default false). It runs `check_build.sh --only T` on
the Linux runner as the service's user. The cache (`APPS_CACHE`) is
`$RUNNER_TOOL_CACHE/vmia/apps`, next to the minirootfs of the other Linux checks. The job writes the
matrix to the job summary and uploads `results.json`, `matrix.md`, `T.log` and every run's log as
the `apps-matrix` artifact. It runs only on demand:

- `regression.yml -f apps=true`, on any ref. The job-start hook (`.github/runner/guard.sh`)
  refuses `regression.yml` today.
- `runtime.yml`'s manual run on main with `apps`, which the hook admits, together with the other
  suites.

On a push it never runs. On the runner it took 210 s with the rootfs cached and about 20 minutes more to build the rootfs; a workload that hangs holds it up to its time limit (40 minutes for `go.test-nethttp`).

## 5a. What was run

On the project's Linux runner (AMD EPYC 9754, 32 CPUs, Ubuntu 24.04, Linux 6.8), 2026-12-14:
`apps.py lock` and both rootfs builds as the CI user inside the CI service's sandbox (the same
systemd properties: `UMask=0077`, `NoNewPrivileges`, `ProtectSystem=strict` with only the CI
directory writable, `ProtectHome`, `PrivateTmp`, no capabilities, `TasksMax=2048`); `apps.py
reference` as root with a cache of its own, which made the committed references (every workload
passed natively); then `check_build.sh --only T` as the CI user in that sandbox, which built its
worker and compared: 15 pass, 3 fail (`go.test-nethttp`, `java.stress`, `node.npm`; 90-known-defects.md,
"应用矩阵"), 694 s with the rootfs cached. The `suites.yml` job itself has not run: the runner's
job-start hook admits `runtime.yml`'s dispatch on main only, and this is not on main yet.

## 6. Not done: phase 2, the other hosts and migration (design notes, no code)

References are what make the next steps possible: Windows and the browser have no native Linux to
compare with, but they can compare with the same `reference/*.result`.

**The Windows x64 worker on the real Windows runner.** The rootfs travels as a pack.
`runtime/tools/pack_rootfs.py` already carries the `user.vmia.owner` records into ELFROOT3's
owner records, which `--wine-worker` relies on today. The Linux `apps` job would build or reuse
the rootfs, pack it (about 1 GB, zstd for the artifact, or a pack kept in the Windows runner's tool
cache keyed by the rootfs digest), and hand it with the Windows worker to a Windows job.
`windows-stage` and `windows` do the same for the smoke test. `apps.py run` needs a comparator
`windows` whose process tree ends through a Job Object, not a subreaper. That is the only
host-specific part of the driver. Each workload gets an upper directory, as under wine. The
existing wine comparator is the model, and the wine findings in 90-known-defects.md predict the
first failures: `fork` does not inherit sockets, and Go's asynchronous preemption.

**WebAssembly (`vmia.wasm` in Node, IR interpreter).** It runs the same pack (`node.mjs --root
PACK`). It is far slower than the shadow engine, so it needs its own time factor, measured on
`sqlite.tx` and `java.version` first, and a chosen subset: `go.build`, `gcc.make-j4` and the Go
std tests would take hours. The network workloads would use a Wisp relay (`--egress wss://...`,
40-wisp.md), with the relay on the same runner. The comparator's process tree is one Node process
(vmia.wasm keeps guest processes in one host process, or worker_threads for `vmia-mt.wasm`), so
ending it is ending that process.

**Mid-run migration.** A workload frozen on one host and resumed on another must still answer the
reference: the strongest form of the snapshot claim (11-snapshot.md, "跨主机迁移"). The driver
would run a workload under `vmia run --name`, freeze it with `vmia snapshot --exit` at a point, and
`vmia restore` the snapshot on the other host with the same rootfs pack. The point would be a
time, or better a `CHECKPOINT` line that `run.sh` prints between a workload's phases. Then it
compares the `RESULT` lines of the whole. Pairs: Linux→Windows, Windows→Linux, Linux→wasm, as
`tests/migrate/across.py` carries its counter today. Constraints to design around:

- A snapshot is refused while a guest has a shared mapping of a host file, an AF_UNIX socket with
  descriptors in flight, or a FUSE mount (AGENTS.md, "Known sharp edges"). PostgreSQL's shared
  memory and sqlite's WAL index are mappings: whether they are tmpfs or host files decides whether
  `postgres.pgbench` and `sqlite.wal` can be frozen at all.
- TCP on the guest's loopback (redis, nginx, Go's net/http tests) is the instance's own
  (38-loopback.md) and can travel. Connections to the outside world cannot, so the network
  workloads freeze only between their fetches.
- The time budget must exclude the time frozen, and the CPU baseline must be one both hosts have
  (`--cpu x86-64-v3-crypto` or lower, never `host`).

None of this is built. What is built is what it stands on: references any host can compare with,
a rootfs any user can build, and limits that need no privilege.
