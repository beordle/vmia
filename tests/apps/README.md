# Application compatibility matrix

`apps.py` runs real applications from Alpine 3.21 x86-64 packages, each with a short workload that
exercises what that kind of program needs from a kernel, natively and under vmia, and compares them.
The question it answers is "does this program work under vmia, and how much slower is it". The
syscall-level suites (`tests/linux`, LTP) cannot answer that question. Defects found with it are in
`runtime/refactor/90-known-defects.md`, "应用矩阵" (the application matrix).

## Running it

```sh
# Once (about 830 MB, about 10 minutes): the rootfs, built natively in a chroot.
python3 tests/apps/apps.py rootfs --cache ~/.cache/vmia-apps

# Every workload: native, then under the Linux worker it builds into OUT.
python3 tests/apps/apps.py run --out OUT --cache ~/.cache/vmia-apps

# A prebuilt worker, some workloads, and the Windows x64 worker under wine as a third comparator.
python3 tests/apps/apps.py run --out OUT --worker build/elfrun-linux --only 'go.*' 'sqlite.*' \
    --wine-worker win/elfrun-engine-test.exe --wineprefix ~/.wine

python3 tests/apps/apps.py list                          # the workloads
python3 tests/apps/apps.py report OUT/results.json       # the matrix again, from the JSON
```

The script needs an x86-64 Linux host and root, because it uses chroot, a mount namespace for the
native runs and cgroup v1 `pids` and `memory`. `runtime/tools/check_build.sh --only T` runs it
(check T). The check is opt-in: neither the default level nor `--full` runs it. `APPS_CACHE`
selects the cache.

Three workloads need the network:

- `pip.*` reaches PyPI.
- `apk.add` reaches dl-cdn.alpinelinux.org.
- `node.npm` reaches registry.npmjs.org.

Behind a proxy that intercepts TLS, the host's CA bundle is copied into the rootfs as
`/etc/ssl/apps-host-ca.crt`. `SSL_CERT_FILE`, `PIP_CERT` and `NODE_EXTRA_CA_CERTS` point at it.

## Files

| File | Role |
| --- | --- |
| `apps.py` | The driver, with the subcommands `rootfs`, `run`, `report` and `list`. It reuses `tests/perf/rootfs.py` to fetch and chroot. |
| `guest/run.sh` | The workloads, as `/apps/run.sh WORKLOAD` inside the rootfs. Each one prints `RESULT ...` lines, which must be the same natively and under vmia. |
| `guest/stress.go` | Goroutines, timers, preemption, GC and net/http on loopback. |
| `guest/hello.go` | What `go.build` compiles, with an empty build cache. |
| `guest/Stress.java` | Threads, JIT, GC and a `ServerSocket` on loopback. |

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
| `node.npm` | `npm install express`. |
| `gcc.make-j4` | `make -j4` of Lua 5.4 with gcc. |

## How a run is judged

- **pass**: the workload succeeded under vmia, and its `RESULT` lines are the same as native's.
- **fail**: the workload exited non-zero, was killed at its time limit, or printed no result.
- **mismatch**: it succeeded, but with different results.
- **n/a**: native failed too. This usually means the network or the host, not vmia.

The **ratio** is vmia's wall-clock time over native's, from one run each. On a shared machine it is
only indicative; `tests/perf` measures performance properly.

The **failure signature** is the first error-like line of the run's output. The full output is in
`OUT/logs/WORKLOAD.COMPARATOR.log`.

Each run is limited by a time budget and a cgroup:

- **Time budget**: the native budget in `WORKLOADS`, times 10 under vmia and 20 under wine, times
  `--timeout-scale`.
- **Cgroup**: at most 1024 pids and 6 GiB of memory. At the time limit, or when the run exits,
  everything left in the cgroup is killed, so a daemon a workload leaves behind dies with it.

## Comparators

| Comparator | Command |
| --- | --- |
| native | `unshare --mount`. It mounts `/proc`, `/dev` and a tmpfs on `/dev/shm`, then runs `chroot ROOT /bin/sh /apps/run.sh W`. |
| vmia | `ELFRUN_ROOT=ROOT elfrun-linux /bin/sh /apps/run.sh W`. |
| wine | `wine elfrun-engine-test.exe run --rootfs PACK --rootfs-upper DIR ...`. The rootfs is packed once (`runtime/windows/build.py pack_rootfs`), because wine resolves the rootfs's absolute symlinks against the host when it is mounted as a directory. Each workload gets an upper directory of its own. Expect wine's own overhead on top of vmia's. |

With `--resume`, the results already in `OUT/results.json` are kept, and only the selected
comparators run again for the selected workloads. For example, `--resume --skip native` runs vmia
again against the earlier native results.
