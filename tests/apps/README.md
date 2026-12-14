# Application compatibility matrix

`apps.py` runs real applications from Alpine 3.21 x86-64 packages, each with a short workload that
exercises what that kind of program needs from a kernel, under vmia, and compares what each answers
with what it answers natively. The question it answers is "does this program work under vmia, and
how much slower is it". The syscall-level suites (`tests/linux`, LTP) cannot answer that question.
Defects found with it are in `runtime/refactor/90-known-defects.md`, "应用矩阵" (the application
matrix); the design is `runtime/refactor/49-app-matrix.md`.

## Running it

```sh
# Every workload under the Linux worker it builds into OUT, compared with the references.
# The first run builds the rootfs (about 1 GB) into the cache; no root needed.
python3 tests/apps/apps.py run --out OUT --cache ~/.cache/vmia-apps

# A prebuilt worker, some workloads, and the Windows x64 worker under wine as another comparator.
python3 tests/apps/apps.py run --out OUT --worker build/vmia --only 'go.*' 'sqlite.*' \
    --wine-worker win/vmia-engine-test.exe --wineprefix ~/.wine

python3 tests/apps/apps.py list                          # the workloads
python3 tests/apps/apps.py report OUT/results.json       # the matrix again, from the JSON
```

`runtime/tools/check_build.sh --only T` runs it (check T), with `APPS_CACHE` as the cache. The
check is opt-in: neither the default level nor `--full` runs it. In CI it is the `apps` job of
`suites.yml`, run on demand: `gh workflow run regression.yml -f apps=true` (or `runtime.yml`'s
manual run with `apps`), never on a push. The job uploads `results.json`, `matrix.md` and the logs,
and its summary is the matrix.

It needs an x86-64 Linux host, and nothing a CI service lacks: no root, no chroot, no namespace,
no cgroup.

## What the matrix compares with: the references

The workloads print `RESULT` lines that do not depend on where they run (counts, checksums,
versions, never timings). So the native answer is made once, by a maintainer, and committed:

| File | Holds |
| --- | --- |
| `reference/WORKLOAD.result` | the workload's `RESULT` lines, natively |
| `reference/reference.json` | the rootfs digest and its packages, the digest of the workload files, the commit, the machine (CPU, CPUs, kernel), when, and each workload's native status, wall time and failure signature |

```sh
sudo python3 tests/apps/apps.py reference --cache ~/.cache/vmia-apps     # all, or --only PATTERN...
```

`reference` needs root: it runs each workload natively in a chroot of the rootfs, in a mount
namespace with `/proc`, `/dev`, a tmpfs `/dev/shm` and the host's `/etc/resolv.conf`. The chroot is
an overlay over the rootfs with an upper directory per run, deleted after it, so that root's
files never land in a rootfs that vmia runs as another user then write. A workload
that fails natively gets no `.result` file, and `run` reports it as n/a. Give `reference` a cache of
its own, not the CI user's: what root writes there (the rootfs, the downloads, the lock file) is
root's, and the CI user could not rebuild or lock it afterwards. The digest is the same, so the
references hold for every user's rootfs built from the lock. Owners the package scripts set are
vmia's records in either rootfs (vmia as root keeps them too), so natively every file is the host
user's who built it; the workloads chown what they need (`postgres.pgbench` its directory).

A reference holds for one rootfs only. Its digest covers the recipe, every package and source of
`packages.lock` and the sources of the programs built into the rootfs. `run` refuses, as an error
that names the packages that differ, to compare against references made from another digest.
When the workloads themselves (`guest/run.sh` and the files it reads) differ from the ones the
references were made with, the matrix says so in its header.

`run --native` (root) also runs each workload natively and compares with that instead.

## The rootfs, without root

`packages.lock` pins every package of the rootfs (name, version, repository, SHA-256 of the
`.apk` file) and the sources it adds (Lua, Go's source for the std tests). `apps.py rootfs`, and
`run` and `reference` when the cache's rootfs has another digest, build it:

1. The pinned Alpine minirootfs is unpacked as a bootstrap. It is only where apk runs.
2. Every locked `.apk` file is fetched into `CACHE/downloads/apk` and checked against the lock.
3. Under vmia, the bootstrap's `apk add --root /target --initdb --no-network` installs exactly
   those files (signatures checked with Alpine's keys, no index) into the new root. Their scripts
   run there as the guest's root, so owners such as `postgres` and set-ID bits are vmia's records
   (`user.vmia.owner`), not host privileges.
4. The programs the workloads run are built in the new root under vmia: the Go stress program, the
   std test binaries from Go's source, and the Java class.

The cache keeps the downloads, so a rootfs can be rebuilt (a recipe change) without the network
once they are there.

Alpine's stable branches keep only the newest build of each package. When a locked version is
replaced on the mirror, a machine without it in its cache cannot build the rootfs, and `rootfs`
says which package is gone. To move on, one commit refreshes both:

```sh
python3 tests/apps/apps.py lock --cache ~/.cache/vmia-apps           # no root; network
sudo python3 tests/apps/apps.py reference --cache ~/.cache/vmia-apps
```

`lock` resolves `BASE` and `PACKAGES` of `apps.py` with apk, under vmia, against the index of
the day, and writes `packages.lock`. The pins of the network workloads are in the repository
too: `guest/pip-constraints.txt` and `guest/npm/package-lock.json`.

## Limits

Each run is a tree of host processes below `apps.py`, which is the child subreaper of everything it
starts. A daemon the workload leaves behind, even orphaned, is still in that tree.

- **Time budget**: the native budget in `WORKLOADS`, times 10 under vmia and 20 under wine, times
  `--timeout-scale`. At the time limit, or when the workload's first process exits, whatever is
  left of the tree is stopped (`SIGSTOP`, so that nothing forks out of it), then killed.
- **Tasks**: `RLIMIT_NPROC` is set to the user's current task count plus 1024. Root ignores it, so
  it does not apply to the native reference runs.
- **Memory**: no bound. The address-space limits (`RLIMIT_AS`, `RLIMIT_DATA`) would refuse the large
  reservations of the JVM, Go and vmia, and cgroups are not available to an unprivileged service.
  Each run records its peak task count (`peak_tasks`, sampled every half second) and the largest
  resident set of its processes (`max_rss_mib`).
- **Not enforced**: memory (above), CPU time (a run is only `nice 10`; its wall-time budget is the
  bound), disk (a run writes in the rootfs's `/tmp/apps` and its own `HOME` there), and tasks of the
  native reference runs (root). The CI service's own `TasksMax=2048` still bounds the whole job.

## How a run is judged

- **pass**: the workload succeeded under vmia, and its `RESULT` lines are the reference's.
- **fail**: the workload exited non-zero, was killed at its time limit, or printed no `RESULT`
  line or an empty one (`run.sh` computes each answer before it says it, so a failing command ends
  the workload instead of leaving the line empty). The same holds natively: such a reference is
  `native failed`.
- **mismatch**: it succeeded, but with other results.
- **n/a**: nothing to compare with. Either the workload failed natively when the references were
  made (`native failed`), or it has no reference (`no reference`), or a host it needs could not be
  reached from this host just before the run (`network: HOST ...`; it is then not run).

The check fails when any workload is fail or mismatch, and names each one. It also names the
workloads that were not compared.

The **ratio** is vmia's wall time over the reference's native one, from another run and maybe
another machine: indicative only. `tests/perf` measures performance properly.

The **failure signature** is the first error-like line of the run's output. The full output is in
`OUT/logs/WORKLOAD.COMPARATOR.log`.

Three workloads need the network:

- `pip.*` reaches PyPI.
- `apk.add` reaches dl-cdn.alpinelinux.org.
- `node.npm` reaches registry.npmjs.org.

Behind a proxy that intercepts TLS, the host's CA bundle is copied into the rootfs as
`/etc/ssl/apps-host-ca.crt`. `SSL_CERT_FILE`, `PIP_CERT` and `NODE_EXTRA_CA_CERTS` point at it.

## Files

| File | Role |
| --- | --- |
| `apps.py` | The driver, with the subcommands `lock`, `rootfs`, `reference`, `run`, `report` and `list`. It reuses `tests/perf/rootfs.py` to fetch the minirootfs and Lua. |
| `packages.lock` | The rootfs: every package and source, pinned. |
| `reference/` | The native answers and times, for that rootfs. |
| `guest/run.sh` | The workloads, as `/apps/run.sh WORKLOAD` inside the rootfs. Each one prints `RESULT ...` lines, which must be the same natively and under vmia. |
| `guest/stress.go` | Goroutines, timers, preemption, GC and net/http on loopback. |
| `guest/hello.go` | What `go.build` compiles, with an empty build cache. |
| `guest/Stress.java` | Threads, JIT, GC and a `ServerSocket` on loopback. |
| `guest/pip-constraints.txt`, `guest/npm/` | The versions `pip.*` and `node.npm` install. |

## The workloads

| Workload | What it exercises |
| --- | --- |
| `go.stress` | The Go scheduler: futexes, `SIGURG` preemption, timers, edge-triggered epoll on TCP. |
| `go.test-sync`, `go.test-time`, `go.test-osexec`, `go.test-nethttp` | `go test -short` of the std packages, as prebuilt test binaries. Alpine strips the std tests from its go package, so `rootfs` adds them from the go source tarball. |
| `go.build` | `go build` with an empty cache: compile, asm and link as child processes. |
| `java.version`, `java.stress` | HotSpot start-up (CPU detection, signals, the code cache), then threads, C2, GC and sockets. |
| `sqlite.wal`, `sqlite.tx` | WAL with 4 reader processes (shared memory, `fcntl` locks); a rollback journal with savepoints. |
| `redis.persist` | `redis-benchmark`, `appendfsync always`, `BGSAVE` and `BGREWRITEAOF` (fork), and a restart from the AOF. |
| `nginx.static` | A master and 2 workers, `ab -c 8`, `nginx -s reload` (new workers), `-s quit`. |
| `pip.pure`, `pip.cext` | venv, a pure-Python package, and a C extension built with gcc. |
| `apk.add` | apk as a guest program: the index, signatures, and a new root. |
| `postgres.pgbench` | `initdb`, `pg_ctl`, `pgbench -c 4` (SysV and POSIX shared memory, many processes), `su`. |
| `node.npm` | `npm ci` of express from a lock file. |
| `gcc.make-j4` | `make -j4` of Lua 5.4 with gcc. |

## Comparators

| Comparator | Command |
| --- | --- |
| vmia | `vmia run -e NAME=VALUE... --root ROOT /bin/sh /apps/run.sh W`. |
| wine | `wine vmia-engine-test.exe run --root PACK --upper DIR ...`. The rootfs is packed once (`runtime/tools/pack_rootfs.py`), because wine resolves the rootfs's absolute symlinks against the host when it is mounted as a directory. Each workload gets an upper directory of its own. Expect wine's own overhead on top of vmia's. |
| native (`reference`, `run --native`; root) | `unshare --mount`. It mounts an overlay of the rootfs, then `/proc`, `/dev`, a tmpfs on `/dev/shm` and the host's resolver in it, then runs `chroot MERGED /bin/sh /apps/run.sh W`. |

With `--resume`, the results already in `OUT/results.json` are kept, and only the selected
comparators run again for the selected workloads.
