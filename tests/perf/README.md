# Performance benchmark suite

Status: **implemented** (phase 2). The first full run and its report are in `results/`, the
gate's baseline in `baseline/`; check P is opt-in ("Regression gate" says why). Where phase 2 had to depart from the phase 1 design, the text below
says what was done and why.

The claim we want to be able to back with numbers: running a Linux ELF under vmia costs little
over running it natively, much less than emulating it (QEMU user mode), and less than or about
the same as a syscall-intercepting sandbox (gVisor). The suite has to produce numbers someone
outside the project would accept: every result says what it measured, against what, on which
machine and build, and how noisy it was. The same suite, cut down, guards against regressions in
`check_build.sh`.

## What exists and what changes

| Today | In the suite |
| --- | --- |
| `calls.c`: call-heavy CPU work (fib, dispatch, interp, unwind), self-timed | kept as is; cases `cpu.fib`, `cpu.dispatch`, `cpu.interp`, `cpu.unwind` |
| `pyloop.py`: the host's python3 (glibc, dynamic) under the worker | kept; `cpu.py-calls`, `cpu.py-dicts`; the same script also runs on Alpine's python3 in the rootfs |
| `forks.c` + `memory.py`: RSS/PSS/private/commit of a forked tree | kept; `mem.forks-static`, `mem.forks-dynamic`; `memory.py` becomes importable (its `main` stays for direct use) |
| `run.sh`: the python3-instances memory section, best-of-3 timing, text output | **retired**: `bench.py` replaces it; its three sections are cases (`mem.python-instances` included), its output is JSON. `refactor/perf-shadow.md` points at the new command |
| `--debug shadow-stats` (one stderr line at `exit_group`) | parsed and attached to every vmia result, from one extra unmeasured run |

New files (phase 2):

| File | Role |
| --- | --- |
| `bench.py` | the driver: `list`, `run`, `report`, `gate` subcommands |
| `workloads.py` | the case registry: one declarative entry per case (group, programs it needs, how it is timed, which comparators can run it and why not) |
| `runners.py` | comparators: how to turn "run argv in rootfs R with env E" into a command for native, vmia (Linux worker, Windows worker under wine), runsc, QEMU user, Firecracker |
| `rootfs.py` | builds the benchmark rootfs from the Alpine minirootfs: pinned apk packages and pinned source tarballs, by SHA-256, into a cache directory outside the repository |
| `micro.c` | one self-timing guest program for the syscall, process, memory, I/O and network cases |
| `hello.c` | the startup program: writes one line and exits |
| `app.sh` | the shell-driven real workloads (`app.compile`, `app.compile-j4`, `app.git`), run by the rootfs's own shell |
| `node_loop.js` | the steady-state part of `app.node` |
| `baseline/linux-x86_64.json` | the gate's committed baseline |
| `results/` | committed full runs: the JSON and the generated report |
| `matrix.py`, `test_matrix.py` | the performance matrix's rounds, retention and tables (below, "The performance matrix") |
| `five.c`, `five_corpus.py`, `wasi_run.mjs`, `wasi_run.py`, `five-requirements.txt` | "same source, five ways" (below): the programs, the zstd corpus, the plain-WASI runners in Node and Wasmtime, and what it installs from PyPI, pinned |

## Cases

Case names are `group.name`, as `tests/elf-runtime/suite.py` names its cases. Each case says what
it isolates; a case that does not isolate something is not worth its run time.

### Startup (`start.*`)

Time from the harness's `posix_spawn` of the command to the first byte on the guest's stdout
(read through a pipe with `select`), and to exit. The harness's own spawn cost is in every
comparator's number equally, including native, so it cancels in the ratio. The first byte is the
case's number (and ratio); the time to exit is recorded beside it (`extra.exit_ms`).

| Case | Program | Isolates |
| --- | --- | --- |
| `start.static` | `hello.c`, static musl, non-PIE | worker start, loader, first translation |
| `start.static-pie` | same, static PIE | the same with a relocated image |
| `start.dynamic-musl` | `hello.c` linked against Alpine's musl, run in the rootfs | dynamic loader, a second image, path resolution in a `--root` |
| `start.dynamic-glibc` | `hello.c` with the host's cc and glibc | glibc's heavier startup (ifunc resolution, more relocations, more mmaps) |
| `start.python` | `python3 -c 'print("hello")'` in the rootfs | a large real program: many images, many pages of code |

The worker keeps the translations an instance shared for later instances of the same program
(runtime/refactor/30-persistent-translations.md), in a directory the runner makes for the run
(`runners.py`, `Vmia.cache_dir`): a case's warmup fills it, so its measured repetitions start as a
user's second run of the program does. (Results before that change, up to
`results/f457797-linux-x86_64.md` and the baseline recorded with them, translated everything in
every repetition.) The host page cache is warm (the files have just been read); we do not drop
caches, because what we want to isolate is the translator, not the disk. (Until the AOT engine was
retired, runtime/refactor/05-engine.md "AOT 退役", it was measured here too, with a cold and a warm
translation cache; `results/f457797-linux-x86_64.md` is such a run.)

### System calls (`sys.*`), from `micro.c`

Each case runs its operation in a loop for a fixed time budget (doubling the iteration count until
one batch takes at least a tenth of the budget, then running the budget), after an in-process
warmup batch, and prints `ns/op`. The loop is in the guest, so the comparators' startup costs
(runsc's sandbox boot, QEMU's translation of the C library) are not in these numbers.

| Case | Isolates |
| --- | --- |
| `sys.getpid` | the bare round trip: guest `syscall` to the kernel layer and back |
| `sys.pipe-rw` | `write` then `read` of 1 byte on a pipe in one process: a round trip that reaches a host fd |
| `sys.pipe-pingpong` | 1 byte back and forth between two processes: two round trips plus two host context switches |
| `sys.clock-gettime` | `clock_gettime(CLOCK_MONOTONIC)` through the vDSO: should not enter the kernel at all; shows what the guest vDSO (`core/task/vdso.c`) and the engine's RDTSC handling cost |
| `sys.futex` | wake/wait ping-pong between two threads: the futex path and a thread switch |

### Processes (`proc.*`), from `micro.c`

| Case | Isolates |
| --- | --- |
| `proc.fork-exit-wait` | fork of a small process, child `_exit`, parent `wait4`: address-space copy, engine state inheritance, the process table |
| `proc.fork-exec` | fork then `execve` of `hello` (static): adds a new image and its loading |
| `proc.posix-spawn` | `posix_spawn` of `hello`: musl uses `clone(CLONE_VM|CLONE_VFORK)`, the worker's vfork path |
| `proc.thread` | `pthread_create` + `pthread_join` of an empty thread: clone of a thread, its engine thread block, TLS |

### Memory (`mem.*`)

| Case | Isolates |
| --- | --- |
| `mem.mmap-munmap` (micro) | map and unmap 64 KiB anonymous: the kernel layer's VMA bookkeeping |
| `mem.page-fault` (micro) | touch each page of a fresh 64 MiB mapping: first-touch faults, ns per page (the worker maps guest memory with host mappings, so this should be the host's own cost) |
| `mem.forks-static`, `mem.forks-dynamic` | `forks.c`: RSS, PSS, private and commit per process of a forked tree (what each extra guest process costs) |
| `mem.python-instances` | four separate python3 processes: what unrelated processes share |

Memory cases report KiB, not time, and are taken once per repetition from `/proc` on the host
(`memory.py`). The case's number is the tree's PSS divided by the number of guest processes (17 for
the forked trees, 4 for the python instances), so that comparators whose host trees have more or
fewer processes are compared per guest process; RSS, PSS, private and commit totals are recorded
beside it. Memory is summed once per address space: a host process that shares another's
(`clone(CLONE_VM)` without `CLONE_THREAD`, such as the Linux worker's keeper) shows that whole
address space in its own `smaps`, and is counted in `host_processes` but not again in the sizes
(`memory.py` tells them apart with `kcmp(KCMP_VM)`). For gVisor and QEMU the tree measured is the host process tree that serves the guest
(the sandbox and gofer, or the QEMU process), which is the memory the host actually spends.

### Translator-bound CPU (`cpu.*`)

`calls.c` (`fib`, `dispatch`, `interp`, `unwind`) and `pyloop.py` (`py-calls`, `py-dicts`), as
`refactor/perf-shadow.md` describes them. These isolate the translated code itself: returns,
indirect branches, code layout, block linking. Self-timed in the guest.

`rsb.c` is not a case: it runs natively, without vmia, and measures only branch shapes (a host
`call`/`ret`, today's `jmp *` return, and the two host-return designs of
`runtime/refactor/perf-shadow.md` step 2), to find out on a machine with a PMU whether the host's
return-stack predictor survives them (`cc -O2 -o rsb tests/perf/rsb.c && ./rsb`).

`calls.c` also has mechanism benchmarks, each of which isolates one kind of branch, so that the
difference between two that differ in one respect measures that respect (a mispredicted target
against a predicted one, say):

| Case | Isolates |
| --- | --- |
| `cpu.ret-mono` | a leaf function called from one call site: a return that always goes to the same place |
| `cpu.ret-poly` | the same leaf called from eight call sites in turn: a return to each of them |
| `cpu.ind-fixed` | an indirect call whose target never changes |
| `cpu.ind-rotate` | an indirect call through a table in a fixed rotation of eight targets |
| `cpu.jcc` | a loop of predictable conditional branches and no calls: the cost of block ends and links |

### I/O (`io.*`), from `micro.c`, in a work directory on the host file system

| Case | Isolates |
| --- | --- |
| `io.write`, `io.read` | 1 MiB sequential writes, then reads, of a 64 MiB file (MB/s): bulk data through the fd layer |
| `io.small-files` | create, `stat`, `open`, `close`, `unlink` of 1,000 files (ns per file): path resolution and fd table |
| `io.walk` | `nftw` over a tree of 2,000 files in 200 directories (ns per entry): `getdents64` and `stat` |
| `io.walk-mt` | four threads of one process each run `io.walk`'s `nftw` over the same tree at once (ns per entry of all walks together, pinned to all CPUs): whether the path calls of one process run in parallel; a runtime that does not serialize them reports about a quarter of `io.walk` |
| `io.walk-image` | `io.walk` of a tree made when the bench root is built (`micro -m`), with the root declared immutable for the run (`--root DIR:immutable`: read-only, names and stats from memory, `runtime/core/fs/indexfs.h`; native runs it in the bench root, other comparators are n/a): what a walk costs when no host call is needed |
| `io.walk-overlay` | `io.walk` with the root an overlay: the bench root as its lower layer over an empty upper layer for each run (`--upper`; native runs it in the bench root, other comparators are n/a): the overlay's lookups and their caching (`runtime/core/fs/overlayfs.h`) |
| `io.walk-mt-overlay`, `io.walk-mt-image` | `io.walk-mt` in the overlay root and in the immutable root (the tree `io.walk-image` walks): whether the overlay's and the index's lookups of one process run in parallel |

Under vmia with `--root`, under gVisor (through its gofer) and in Firecracker (a virtio block
device) the path differs per comparator by design; that difference is what the cases show.

### Network (`net.*`), from `micro.c`, on the guest's private loopback

Both ends are in the same instance: the parent listens on `127.0.0.1`, a forked child connects.
Under vmia this goes through the instance's loopback table (`refactor/10-network.md`); under gVisor
through its netstack; natively through the host's loopback.

| Case | Isolates |
| --- | --- |
| `net.tcp-connect` | connect, accept and close (ns per connection): the loopback table's bind/lookup/free work |
| `net.tcp-latency` | 1-byte ping-pong on an established connection (ns per round trip) |
| `net.tcp-throughput` | 64 KiB writes streamed one way (MB/s) |

### Real workloads (`app.*`), entirely guest programs in the benchmark rootfs

The rootfs is the Alpine 3.21 x86-64 minirootfs plus pinned packages (`rootfs.py`). Everything runs
inside it: the shell, the compiler, the tools. Timed externally (wall time to exit, and the
children's user+system CPU time from `wait4`), so translation and startup are included, as a user
would experience them.

| Case | What runs | Isolates |
| --- | --- | --- |
| `app.compile` | `make` of Lua 5.4 (about 35 C files) with Alpine's gcc, `-j1` | a fork/exec-heavy pipeline of short processes (`cc1`, `as`, `ld`) on many images: startup and translation dominate |
| `app.compile-j4` | the same with `-j4` | the same under parallel processes (loopback/process table contention) |
| `app.python` | `pyloop.py` on Alpine's python3 (its bare startup is `start.python`) | a large interpreter: startup and steady state |
| `app.sqlite` | `speedtest1 --size 25` on a database file in the work directory (built in the rootfs from the pinned SQLite source) | a mix of CPU, `pread`/`pwrite` and `fsync` |
| `app.git` | in a repository of the Lua tree: `git init`, `add`, `commit`, `status`, `clone` (local, `--no-hardlinks`), `log -p` | many small files, `stat`-heavy, fork/exec of helpers |
| `app.node` | `node_loop.js` (JSON round trips and a hot loop) | a JIT: code written at run time, the shadow engine's write watch |

`app.sqlite`, `app.python` and `app.node` run their one program directly rather than through a
shell, so that QEMU (which cannot follow `execve`) can run them too.

**Caps, found in phase 2.** The real workloads take long enough under some comparators that 10
repetitions of each would take most of a day, so each has a repetition cap and a timeout
(`workloads.py`): the compile cases 3 repetitions and 300 s, `app.git`, `app.sqlite` and
`app.node` 5. A configuration that exceeds the timeout is `FAIL` with that reason and is not
repeated. The compile cases were the reason: they take 7 s natively, and before the AOT of every
mapped image was merged a single `cc1` run on one Lua file took about a minute under the worker
(shadow) to four (AOT). In the first committed run `app.compile` takes 36–39 s under the worker
(4.6–5.0× native), well inside the cap. `app.compile-j4` does not finish under either engine: GNU
make's jobserver loop spins (the guest's `pselect6` on the jobserver descriptor returns 1 over and
over, no `cc1` running), so the case times out; that is a correctness bug to fix in the worker, not
a cost, and the report lists it under "Not run".

Pinned versions (Alpine 3.21 main/community, x86-64, as indexed today): gcc 14.2.0-r4, musl-dev
1.2.5-r12, make 4.4.1-r2, python3 3.12.16-r0, git 2.47.3-r0, nodejs 22.23.5-r0; Lua 5.4.7 and the
SQLite 3.48.0 source tree (for `speedtest1.c`, which is not in the amalgamation) from their
upstream sites. `rootfs.py` records the SHA-256 of every file it fetched in the rootfs and the
harness copies that manifest into each result; when the mirror has replaced a pinned revision,
`rootfs.py` stops with a message naming it and the pin is updated in a commit. `tcc` is only in
Alpine's edge/testing, not in 3.21 main or community, so the compile case uses gcc. Without network
(no rootfs), the `app.*` and rootfs-based `start.*` cases SKIP with that reason.

### JIT (`jit.*`): code the guest writes and then runs

What a JIT's code costs a translator that watches the code it translated for writes
(`runtime/refactor/perf-shadow.md`, "JIT"). Every case is reported twice: `CASE-warmup` is the
first operations from fresh code memory (everything translated for the first time), `CASE` the
steady state after them. Both are timed by the guest. The unmeasured statistics run of each
configuration also runs under `perf stat` and records, for the whole host process tree, the
`mprotect` calls, the signals delivered (a write watch's fault is one) and the page faults
(`host_counts` in `results.json`; the report's "Host counts" table puts them beside the engine's
`blocks`, `invalidations`, `watch_faults` and `shared_drops`). Native runs show what the program
itself costs the host.

| Case | What runs | Isolates |
| --- | --- | --- |
| `jit.patch` | `jit.c`: four 16 KiB pages of code; an operation changes the immediate of one of eight stubs in the first 4 KiB of a page, calls it, and calls the three functions in the page's other 4 KiB, which never change (ns per operation) | an inline cache: a few bytes changed and run at once, next to code that does not change |
| `jit.patch-mt` | `jit.patch` while a second thread calls the unchanging functions of the same pages in a loop (pinned to two CPUs) | what changing the protection of a page costs the other threads that run code in it |
| `jit.emit` | `jit.c`: 4 KiB of new code (64 functions of 64 bytes) written into a 1 MiB region, round robin, then each function called once (ns per 4 KiB) | a JIT that writes whole functions, and reuses its code space |
| `jit.dual` | `jit.patch` with two memfds, each mapped read-write and read-execute: the stubs written through one object's read-write mapping and run through its read-execute one; the unchanging functions in the other object | a dual-mapped JIT, and whether a write to one object costs the code of another |
| `jit.node` | `node_jit.js` on Alpine's node: rounds of new functions from source, each run until V8's optimizing tiers compile it, and a call site that sees many object shapes (ms per round) | V8: its compilers' code and its inline caches |
| `jit.java` | `Jit.java` on the host's JDK (`javac` at build time; the case fails without one): rounds of new hidden classes run until HotSpot compiles them, and a call site that sees one more class each round (ms per round) | HotSpot: C1 and C2 code, inline caches, deoptimization |
| `jit.wasm` | `node_wasm.js` on Alpine's node: rounds of a new WebAssembly module (32 functions), compiled by Liftoff and again by TurboFan as its functions get hot (ms per round) | V8's WebAssembly tiers: code written by background threads and patched into a jump table |
| `jit.php` | `php_jit.php` on the host's PHP with OPcache's tracing JIT: rounds of a new included file of functions run until their loops are traced and compiled, and a function that sees values of more types each round (ms per round) | PHP's JIT: its code buffer is shared memory, made writable and executable in turn |

`jit.c` is built for x86-64 here; built for AArch64 (`zig cc -target aarch64-linux-musl -O2
-static tests/perf/jit.c -o jit`) it makes its code visible as the architecture requires
(`DC CVAU`, `IC IVAU`) and runs the same cases on an AArch64 worker.

### Threads (`mt.*`): several threads that need the translator at once

What a translator that serves the threads of one process costs them when they need it together:
new code needed by several threads, lookups its tables miss, code space that runs out. `mt.c`'s
cases run four threads (pinned to all CPUs); the `-1t` cases run the same with one thread, the
reference a translator that does not serialize its threads should stay near. Each is timed by the
guest. `refactor/perf-shadow.md` step 15 has the numbers.

| Case | What runs | Isolates |
| --- | --- | --- |
| `mt.cold`, `mt.cold-first` | `mt.c`: each round a new region of 1024 generated functions (three blocks each, code that does not change), which every thread calls once, each from a different function on; ns per function of a round (`-first`: the first round) | translation of new code that every thread needs at once |
| `mt.poly`, `mt.poly-warmup` | `mt.c`: 131072 small functions (`-warmup`: the first call of each), then every thread calls them at random through a table of pointers; ns per call of each thread | the dispatcher's lookup of targets that the inline lookups miss |
| `mt.recycle`, `mt.recycle-emit` | `mt.c` with four code banks of 1 MiB (`--debug shadow-banks=4:1048576`): three threads call 64 functions that never change in a loop (ns per call), one makes new regions as `mt.cold` does and runs each once (`-emit`: ns per function) | code space that fills and is reused while other threads run hot code |
| `mt.java`, `mt.java-warmup` | `Mt.java` on the host's JDK: rounds of four pool threads running a mix of library code (formatting, regular expressions, big numbers, collections, streams); ms per round (`-warmup`: the first) | a JVM whose threads need its code, and its compilers', together |
| `mt.node`, `mt.node-warmup` | `node_mt.js` on Alpine's node: rounds of four `worker_threads` workers running a mix of JSON, regular expressions, strings and sorting; ms per round | V8 isolates on threads of one process, each compiling its own code |
| `mt.jsc`, `mt.jsc-warmup` | `jsc_mt.js` on the host's JavaScriptCore shell (`jsc`, Debian/Ubuntu package `libjavascriptcoregtk-bin`): rounds of four test262 agents (`$262.agent`, the shell's threads; it has no Worker) running an Octane-style mix (objects and virtual calls, propagation, integer arithmetic, regular expressions, sorting); ms per round | WebKit's engine and JITs on threads of one process, each agent a VM of its own |
| `mt.io`, `mt.io-1t` | `mtio.c`: each thread writes one byte to a socket pair of its own and reads it back, nothing sleeps; ns per write and read of a thread (`-1t`: one thread) | whether the descriptor calls of one process run in parallel: a runtime that runs them one at a time reports about four times `mt.io-1t` |
| `mt.io-file`, `mt.io-file-1t` | `mtio.c`: each thread `pwrite`s one byte to a regular file of its own and `pread`s it back (an unlinked file in `/tmp`); ns per pair of a thread | the same, for calls the host kernel serves, where nothing above the descriptor table is shared between the threads |
| `mt.io-blocked` | `mtio.c`: as `mt.io` with three threads, while a fourth sleeps in `read(2)` of an empty pipe | whether a thread asleep in a descriptor call holds the others up |
| `mt.io-pingpong` | `mtio.c`: two pairs of threads, each pair bouncing a byte over a socket pair of its own (every read sleeps until the partner writes); ns per round trip of a pair | descriptor calls that sleep and wake each other, as IPC threads do |

A case may give its program environment of its own (`Case.env` in `workloads.py`); the
comparators it does not concern ignore it.

## Comparators

The **ratio** reported everywhere is *comparator / native* for the same case on the same machine
in the same run (higher is slower; for throughput cases the ratio is inverted so that higher is
still slower). Native is the baseline because it is the only one every reader understands, and
because it makes the gate portable between machines.

| Comparator | How it runs a case | Available here |
| --- | --- | --- |
| `native` | the program directly; rootfs cases with `chroot` (the harness runs as root here; elsewhere `unshare -r` with a bind mount) | yes |
| `vmia` (`linux` backend) | `runtime/worker/linux_x86_64.c` worker built by `runtime/tools/build_linux.sh`; `vmia run --cpu`, `--root` for rootfs cases | yes |
| `vmia` (`windows-wine` backend) | the Windows x64 worker's engine-test build (`tools/build_windows.sh --engine-test`) under wine, `--rootfs`, `--cpu=` | yes, **indicative only** (below) |
| `runsc-systrap`, `runsc-ptrace` | gVisor `runsc run` on a generated OCI bundle whose root is the benchmark rootfs (or a minimal one holding the static programs); `--network=none` (its netstack still has loopback), `--ignore-cgroups`; the I/O work directory bind-mounted | yes: release `20241118.0` downloaded from `storage.googleapis.com/gvisor/releases` works with both platforms here. Ubuntu's `runsc` package (20230807) hangs at sandbox start and is not used. The KVM platform needs `/dev/kvm` |
| `qemu` | `qemu-x86_64 -cpu max` (TCG: a real emulator on the same architecture); rootfs cases run with `-L ROOT` (QEMU loads the interpreter and libraries from the root; it does not confine the program, so the run's guest-path arguments, `/bench/...`, are passed as host paths) | yes: Ubuntu's `qemu-user` 8.2.2 installs and runs |
| `firecracker` | a microVM booting the same rootfs as an ext4 image, whose init runs the case and prints its result line on the serial console | **no**: there is no `/dev/kvm` here (this machine is itself a Firecracker guest, kernel `6.18.44-fc`). The runner is written so the suite runs it unchanged on a KVM host (`--firecracker BIN --kernel VMLINUX`) |

Not every comparator can run every case, and the report says why instead of leaving a blank:

- **QEMU user mode does not follow `execve`**: on a same-architecture host the new program runs
  natively unless binfmt_misc hands it back to QEMU, and registering QEMU for the host's own ELF
  type would capture every program on the machine. So `proc.fork-exec`, `proc.posix-spawn`,
  `app.compile`, `app.git` and the shell-driven parts are `n/a` for `qemu`; reporting them would
  mostly measure native execution.
- gVisor's startup includes booting its sandbox (sentry and gofer). `start.*` reports that as it
  is ("time to the first output of a sandboxed process"), and the report states it next to the
  number; the in-guest cases exclude it.
- Firecracker's startup is a VM boot; same treatment. Its in-guest cases are comparable as they
  are.

## Methodology

- **Repetitions.** Every (case, configuration) runs `--warmup` unmeasured times (default 1) and
  then `--repeat` measured times (default 10 for a full run, 5 for the gate). Each repetition is a
  new process. We report **median** and **p95** (nearest rank; with 10 samples it is the largest
  but one, and the report says so), plus min, max and the coefficient of variation. No best-of-N:
  minimums flatter whichever comparator is noisiest.
- **Interleaving.** Repetitions go round-robin over the configurations of a case (native, vmia,
  runsc, qemu, native, ...), not one configuration after another, so slow drift
  of the machine spreads over all of them instead of landing on one.
- **CPU pinning.** Single-threaded cases run on one CPU (`sched_setaffinity` in the child before
  exec, as `taskset -c K` does; the same CPU for every comparator; children inherit it);
  two-party cases (pingpong, futex, thread, network) get a fixed pair and `-j4` all CPUs. Pinning
  is recorded. **Exception, found in phase 2:** gVisor runs on all CPUs for every case. Its
  systrap platform hands each system call from the guest's stub thread to the sentry while the
  other side spins on another CPU; pinned to one or two CPUs every call becomes scheduler round
  trips (getpid 23–30 µs here against 3–5 µs unpinned), which measures the pinning, not gVisor. This VM has no `isolcpus` and no
  frequency control (no `cpufreq`), so pinning reduces migration noise but cannot remove other
  tenants; the report says so.
- **Noise detection.** Three signals, each recorded with the run:
  1. a *calibration probe* (a fixed native spin loop and a fixed native syscall loop) runs before
     the run, every few cases and after it; drift of more than 5% between probes marks every
     result measured in between `noisy`;
  2. the coefficient of variation of each result: above 5% (CPU) or 10% (I/O, network, startup)
     marks it `noisy`;
  3. load average and the number of runnable tasks before and after.
  The report prints noisy results in a separate style and the gate retries a noisy failing case
  once before it fails.
- **What every result records.** Host (OS, kernel, virtualization: CPUID hypervisor bit,
  `systemd-detect-virt` if present), CPU model, flags and highest x86-64 level, core count, memory;
  repository commit and whether the tree is dirty; SHA-256 of the worker binary; engine, CPU
  baseline; compiler versions (zig, cc), comparator versions (runsc, qemu, wine);
  pinning; harness schema version; timestamps.
- **Engine statistics.** For each vmia configuration one extra unmeasured run with
  `--debug shadow-stats` (stats are printed at `exit_group`, so this run is not timed); the parsed
  fields (`blocks`, `lookups`, `indirect_misses`, bank and metadata bytes) are attached to the result. Overheads are explained from these, not guessed.
- **Profiles.** `bench.py run --perf-record LABEL...` samples one extra run of each named
  configuration (for example `vmia-shadow`) per case with `perf record -e cpu-clock`, keeps the
  `perf report` in `OUT/profiles/` and attaches the hottest symbols to the result.
  This VM exposes no hardware PMU (cycles, instructions and branch-misses are "not supported"), so
  only time sampling is available here: it attributes time to worker functions (dispatch,
  trampolines, the kernel layer) versus translated code (anonymous executable memory), which is
  enough to rank overheads. `perf` comes from Ubuntu's `linux-tools-generic` (6.8 tools, they run
  on this 6.18 kernel). Branch-miss figures need real hardware and are left to a run elsewhere.

## Matrix

| Axis | Values |
| --- | --- |
| backend | `linux` (Linux x86-64 worker); `windows-wine` (Windows x64 worker under wine) |
| engine | `shadow` (the only one) |
| CPU baseline | `host` (default); `x86-64-v2`; `x86-64-v3` where the host has it (here it has up to v4) |

A full run does not take the full product; each axis is crossed only with the cases it can change:

- `linux` × `host`: every case.
- CPU baseline sweep (`x86-64-v2`, `x86-64-v3`) on `linux`: `start.*` and `cpu.*`
  only. The baseline changes which instructions the guest is allowed and what CPUID says (so which
  ifunc variants glibc picks), which shows in CPU-bound code and in startup, not in syscall costs.
- `windows-wine` × shadow × `host`: `start.static`, `sys.*`, `proc.fork-exit-wait`, `cpu.*`. Every
  `windows-wine` result is labelled **indicative**: wine implements Win32 on top of Linux, so a
  syscall under it is several translations deep, its process creation is not Windows', and its
  timing says nothing reliable about real Windows. These numbers exist to catch large regressions
  in the Windows worker and to be replaced by a run on real Windows; the report never compares
  them with the other comparators.
- macOS (aarch64 worker) and Windows ARM64 are not runnable here; `runners.py` keeps the backend
  an abstraction (a command template plus a way to point it at a rootfs), so adding them is a new
  runner, not a new harness.

## Outputs

### JSON

One file per run, schema `vmia-perf/1`:

```json
{
  "schema": "vmia-perf/1",
  "backend": "linux",
  "host": {"os": "...", "kernel": "...", "virtualization": "...", "cpu": "...", "x86_64_level": "v4", "cpus": 4, "memory_kib": 0},
  "build": {"commit": "...", "dirty": false, "worker_sha256": "...", "zig": "0.15.2", "cc": "..."},
  "comparators": {"runsc": "release-20241118.0", "qemu": "8.2.2"},
  "options": {"repeat": 10, "warmup": 1, "pin": "2", "budget_ms": 200},
  "noise": {"probes": [], "loadavg_before": [], "loadavg_after": []},
  "results": [
    {"case": "sys.getpid", "result": "PASS",
     "config": {"comparator": "vmia", "backend": "linux", "engine": "shadow", "cpu": "host"},
     "unit": "ns/op", "better": "lower",
     "samples": [], "median": 0, "p95": 0, "min": 0, "max": 0, "cv": 0, "noisy": false,
     "ratio_to_native": 0, "engine_stats": {}}
  ]
}
```

`result` is `PASS`, `FAIL` (the program failed or printed the wrong check value) or `SKIP` (with
`detail` saying why: comparator missing, `n/a` for this comparator, rootfs offline).

### Regression gate: check `P`

A new letter in `runtime/tools/check_build.sh`, skipped where L is skipped (not an x86-64 Linux
host). It builds the Linux worker and runs `bench.py gate`: a fixed subset that takes under a
minute, native and vmia only, `--repeat 5`:

`start.static`, `sys.getpid`, `sys.pipe-rw`, `proc.fork-exit-wait`,
`mem.page-fault`, `cpu.fib`, `cpu.dispatch`, `mem.forks-static` (PSS per process), `io.walk`,
`io.walk-mt`.

It compares each **ratio to native** (not absolute time, so the baseline holds across machines of
the same kind) with `baseline/linux-x86_64.json`:

- ratio > 1.75 × baseline ratio (and the absolute difference above a small floor, so a 40 ns case
  cannot fail on a 30 ns wobble): **fail**, after one retry of that case;
- ratio > 1.25 × baseline: reported as a warning;
- ratio < 0.6 × baseline: reported, suggesting `bench.py gate --update` to take the improvement in.

A case that runs another one's work on several threads of one process is also held to that case
(`workloads.GATE_SCALING`): `io.walk-mt`'s four walkers must take at most half of `io.walk`'s time
per entry under vmia (`runtime/refactor/29-host-files.md`, 7.2a), that is a speedup of 2. A host
whose own kernel does not get there (on the 4-core VM of the baseline, native `io.walk-mt` is only
about 1.2 times as fast per entry as native `io.walk`: the walkers contend in the host's dcache)
cannot show it under vmia either, so the speedup needed is the smaller of 2 and native's, divided
by the warning margin (1.25) for noise; below it the gate fails, after one retry of both cases.
This catches path calls of one process that serialize again (before 7.2a, a mounted file system
that was not `KernelFsOps.concurrent` made every path call of the process take the tables alone:
`io.walk-mt` was then slower per entry than `io.walk`).

The thresholds are deliberately generous: the gate's job is to stop a change that doubles a cost,
not to resolve 5%. Finer comparisons are what the full run and its report are for. `--update`
rewrites the baseline from a fresh gate run on demand; the commit that changes the baseline says
why.

The gate does not run on `windows-wine`.

**P is not in the default set** (`check_build.sh --only P` runs it; when asked for, it runs in a
stage of its own after L, S and N, so that nothing else of the check competes with it). Two
reasons, both measured on this 4-core VM on the commit of the first full run:

- *Time.* A gate run takes 34–36 s on a quiet machine (load average about 1) and 49–60 s at load
  5–8, the worker build included. A check that runs on every merge has to stay at a few seconds;
  half a minute is the full suite's job.
- *False failures under load.* Five consecutive runs at load about 1: no failure, no warning. Five
  consecutive runs with six extra CPU-bound processes (load 4.5–8): one failure
  (`proc.fork-exit-wait` at 2.0× and 2.9× the baseline ratio, after its retry), twelve warnings
  (`sys.getpid`, `mem.page-fault`, `cpu.fib`, `proc.fork-exit-wait`) and spurious improvements. The
  machines that run `check_build.sh` on every merge sit at load 8–9, so P would fail merges that
  changed nothing.

It becomes a default letter when both change: a subset that runs in seconds, and five
consecutive runs under the merge machines' load with no false failure.

### Full run and report

`bench.py run --matrix full --out DIR` runs the matrix above and writes `DIR/results.json`;
`bench.py report DIR/results.json` writes Markdown: the run's metadata; a table per group with one
row per case and columns for native (absolute), then each comparator as ratio (median, with p95 in
small print), noisy results marked, `n/a` with its reason; the engine statistics next to each vmia
row; then the CPU-baseline sweep and the indicative wine table separately. Committed runs go to
`results/` (JSON and report), with the commit they measured in the file name.

### The performance matrix

A continuously updated table of vmia/native ratios across machines: `.github/workflows/perf.yml`
runs a small set every night (and on dispatch and each `v*` tag), and its `publish` job keeps the
last 10 rounds of each series on the `perf-data` branch with a generated `BENCHMARKS.md`,
`summary.svg` (embedded in the top-level README) and `summary.json`. The design, and what it does
not cover, is `runtime/refactor/55-perf-matrix.md`.

- **What runs**: `bench.py run --matrix ci --rootless --repeat 5 --configs LABEL`: native and one
  vmia configuration, interleaved, on the cases of `workloads.CI` (`start.static`, `sys.getpid`,
  `sys.pipe-rw`, `proc.fork-exit-wait`, `proc.fork-exec`, `mem.page-fault`, `cpu.fib`,
  `cpu.dispatch`, `cpu.interp`, `cpu.jcc`, `io.small-files`, `net.tcp-latency`), none of which needs
  the benchmark rootfs. `--cases` replaces the set.
- **`--rootless`**: native runs the run's own programs where they are, their `/bench` paths given as
  host paths (as QEMU gets them), without `chroot`, device nodes or a mounted `/proc`, so the run
  needs no root: the project's runner is an unprivileged service (`NoNewPrivileges`), and GitHub's
  runners need no `sudo` either. The benchmark rootfs's cases (`app.*`, the rootfs-based `start.*`)
  are skipped so, saying why.
- **`--wasm-node NODE`**: also `vmia-wasm`, vmia.wasm (`runtime/tools/build_wasm.sh`) in that Node
  through `runtime/embed/js/node.mjs`, the bench root packed into its image once after the build
  (what a run writes stays in the instance's memory). Each run starts Node and compiles the module;
  that is in `start.static`'s number (the result's `startup_note` says so), not in the self-timed
  cases. x86-64 hosts only.
- **AArch64**: on a Linux AArch64 host `run --matrix ci` builds the Linux AArch64 worker
  (`build_linux.sh --arch aarch64`) and the guest programs for AArch64, and runs vmia without
  `--cpu`. Nothing else of `bench.py` runs there. **Not run yet**: it was written in an x86-64
  container, where the guest programs were built for AArch64 and run under qemu-aarch64 (micro.c's
  `sys.getpid`, calls.c); the worker cannot run under qemu-user, so the first run of the series is
  the first run of the AArch64 worker under the harness.
- **`matrix.py`**: `record` splits a results file into one round per series (a vmia configuration
  on one machine: platform, architecture, normalized CPU model, hosted or self-hosted) with the
  run's metadata; `update` adds rounds to a checkout of `perf-data`, keeps the newest 10 of each
  series and regenerates the tables; `render` only regenerates. Its unit test,
  `test_matrix.py`, runs in check A on synthetic results.

Measured here (4-CPU x86-64 container, shared, load average 2 to 3): the set with `--repeat 5`,
native, `vmia-shadow` and `vmia-wasm` in one run, took 2 min 35 s, and 1 min 21 s again on the committed tree (builds cached).

### Same source, five ways

`bench.py run --matrix five` answers one question with one table: what the same C source costs on
each of the ways vmia can run it, as time relative to that source built for the host and run
natively. `five.c` is one program per workload (chosen when it is compiled: the wasm32 channel's
`_start` hands `main` no arguments), built from the same source with the same `-O2` four ways:

| Configuration | Way | Program |
| --- | --- | --- |
| `native` | 1. the baseline | static musl ELF for the host (`zig cc -target ARCH-linux-musl`), run directly |
| `vmia-shadow` | 2. vmia on a native host | the same file under `vmia run` (the Linux worker) |
| `vmia-wasm32` | 3. vmia's native wasm32 channel | `vmia-cc` build (`runtime/tools/build_guest_wasm_sdk.sh`, refactor/54-native-wasm-guest.md), run by vmia.wasm in Node from the bench pack |
| `wasi-node`, `wasmtime` | 4. plain WebAssembly, no vmia | `zig cc -target wasm32-wasi` build, run by Node's own WASI (`wasi_run.mjs`) and by Wasmtime (`wasi_run.py`, the `wasmtime` package) |
| `vmia-wasm` | 5. vmia's compatibility path in WebAssembly | the x86-64 ELF of 2 (on an AArch64 host the x86-64 build of the same source) run by vmia.wasm's IR interpreter in Node |

| Case | Workload |
| --- | --- |
| `five.fib`, `five.dispatch`, `five.interp`, `five.jcc` | `calls.c`'s kernels (the `cpu.*` cases), included as they are; sized to a few hundred ms natively |
| `five.zstd` | the vendored Zstandard decoder (`runtime/third_party/zstd`, unchanged) decompressing a frame of its own sources (0.9 MB, level 19: `five_corpus.py`) 160 times |
| `five.zstd-fork` | the same 160 decompressions in four children of `fork()`, each writing its last output (0.9 MB) and checksum to the parent through a pipe; the parent reads them all and `waitpid`s each. Plain WASI cannot: its cells say "not possible (no fork)" |

Each program runs its workload once at a sixteenth of its size (unmeasured: V8 and Wasmtime tier the
code up, vmia translates it), then in full, timed inside the program; that is the case's number (the
steady state: no process start, no module compilation). The harness also records the time from
spawn to exit (`extra.exit_ms`, and `exit_ratio_to_native`), which includes starting Node and
compiling vmia.wasm and the guest module (ways 3 and 5), starting Node (`wasi-node`), starting
Python and compiling the module with Cranelift (`wasmtime`). Every way prints a checksum of its
result; a way whose checksum differs from native's fails the case. Everything is pinned to one CPU
(the four children of `zstd-fork` too, natively as well), interleaved, as the rest of the suite.

What it needs beyond the matrix: Node (`--wasm-node`, default `node`), and from PyPI, pinned by
version and SHA-256 in `five-requirements.txt`, `wasmtime` (Wasmtime 51's C API, bundled in the
wheel) and `zstandard` (the corpus's encoder, so that every machine decompresses the same frame).
Without `wasmtime` that configuration is skipped, saying why.

```sh
python3 -m pip install --user --require-hashes --no-deps -r tests/perf/five-requirements.txt
ZIG=... python3 tests/perf/bench.py run --matrix five --rootless --repeat 5 --out OUT
python3 tests/perf/bench.py report OUT/results.json     # the "five" table, timed and spawn to exit
```

`perf.yml`'s `five` job runs this on GitHub's hosted x86-64 and ARM64 runners each night;
`matrix.py record` makes each run one round of a series `five-ways-ARCH-CPU-hosted`, and
BENCHMARKS.md on `perf-data` shows each series in a table of its own ("Same source, five ways").
The design, what is fair about it and what is not: `runtime/refactor/55-perf-matrix.md`, section 8.

## Relation to the compatibility matrix runner

Another piece of work is designing a compatibility-matrix runner (evolving
`tests/elf-runtime/suite.py`, adding `tests/external/`). The two answer different questions
(*does it run* against *how fast*), and neither waits for the other. Where they meet, they share
conventions rather than code:

- **Result records.** Both use `suite.py`'s shape: a top-level `backend` and `host`, and a
  `results` list of records with `case`, `result` (`PASS`/`FAIL`/`SKIP`) and `detail`. The perf
  record adds measurement fields; a tool that only reads `case`/`result` reads both files.
- **Case names.** `group.name`, as `suite.py` does. Perf groups (`start`, `sys`, `proc`, `mem`,
  `cpu`, `io`, `net`, `app`) do not collide with its groups.
- **Host metadata.** One function that describes the machine (`host` block above). Perf defines
  it first in `bench.py`; if the matrix runner needs the same, it moves to a shared module both
  import, in whichever change comes second.
- **Real programs.** If `tests/external/` ends up with pinned real-program fixtures (sources,
  packages, rootfs recipes), the `app.*` cases should take them from there instead of `rootfs.py`
  keeping its own list. Until then `rootfs.py` owns the benchmark rootfs.

## Running it

```sh
# One-time: the benchmark rootfs and the pinned gVisor release (needs network and root; cached
# outside the repository, every download checked against its SHA-256)
python3 tests/perf/rootfs.py --cache ~/.cache/vmia-perf

# Full run and report (as root; --rootfs and --runsc default to the cache above). On a KVM host,
# add --firecracker BIN --kernel VMLINUX.
ZIG=... WINEPREFIX=... python3 tests/perf/bench.py run --matrix full --out OUT
python3 tests/perf/bench.py report OUT/results.json --out OUT/report.md

# Some cases only, fewer comparators, a perf profile of one configuration
ZIG=... python3 tests/perf/bench.py run --matrix main --cases sys proc.fork-exec --perf-record vmia-shadow --out OUT

# The gate, as check P runs it; --update rewrites baseline/linux-x86_64.json from the run
ZIG=... python3 tests/perf/bench.py gate --out OUT
```

### Comparing builds

`--worker LABEL=PATH` adds another build of the Linux worker as configuration `vmia-LABEL`, and
`--wine-worker LABEL=PATH` another build of the Windows worker's engine-test build as
`vmia-wine-LABEL` (on the cases of the wine sweep); `--configs LABEL...` keeps only the named
configurations (native always stays, every ratio is to it). Their repetitions interleave with the
others' as any configuration's do, so an A/B comparison of two builds is one run per round, and
drift of the machine lands on both:

```sh
ZIG=... python3 tests/perf/bench.py run --matrix main --cases cpu --worker A=a/vmia \
    --worker B=b/vmia --configs vmia-A vmia-B --out OUT
```

A profile (`--perf-record`) of a vmia configuration runs vmia with `--debug shadow-perfmap`:
the engine writes `/tmp/perf-PID.map`, which names each piece of translated code
`shadow.KIND.RIP` (KIND: `body`, the guest's instructions; `lookup`, an inline indirect-branch
lookup; `stub`, exit stubs; `bank`, a bank's trampoline stubs), and the result's profile starts with
the share of samples in each kind.

The engine's counting build (`EXTRA_CFLAGS=-DX86_SHADOW_COUNTERS=1 sh runtime/tools/build_linux.sh`)
counts, in translated code, how each return, indirect call and indirect jump found its target,
and adds the counts to the `--debug shadow-stats` line. It is for hit rates only: its timings mean nothing.
The aarch64 engine's is `-DAARCH64_SHADOW_COUNTERS=1`, with `runtime/tools/build_macos.sh` (macOS) or
`build_windows.sh --arch aarch64`, the counts in the `--debug shadow-stats` line (`vmia shadow` on macOS);
`refactor/perf-shadow.md` step 14 has the commands for timing ARM hardware.

On a shared machine, `--lock FILE` holds an flock on FILE around each single run (at most one
case's timeout), never the whole matrix: jobs that take the same lock keep the machine quiet while
a run is measured and wait at most one run. The other side of the bargain: each of the full run's
thousand-odd runs then queues behind whatever holds the lock. Where other jobs hold it for a whole
`check_build.sh` (minutes each, five queued here at once), a full run under `--lock` does not finish
in a day, so the committed full runs are taken without it and their noise is reported instead.

`bench.py list` prints the cases with their roots, timing and the comparators they are n/a for.

### Darwin metadata on Apple Silicon

After building two macOS workers, run the following command from the repository root.

```sh
python3 tests/perf/darwin_metadata.py /path/to/new/vmia \
    --before /path/to/old/vmia --rounds 10 --out /tmp/vmia-metadata.json
```

Omit `--before` to compare one build with native macOS. The probe checks the results
of each call and never launches Finder. It measures a volume capability request on
an open root descriptor, two combined directory mount and path queries, and the
file identity and stat of the Finder bundle. Two deeper probes check access to its
Resources directory and time an open, fstat and close. Two more time stat and open/close
through the system links to the timezone file at `/etc/localtime`. The final pair times lstat and readlink on the
CoreFoundation framework symlink. Each worker uses Shadow, denied network
egress, a read-only host lower layer, and its own temporary upper layer containing
an empty `System` directory. The probe and write layers are removed after the run.

By default the worker sends filesystem requests to the launcher. For a separate
measurement of the direct path used in unsandboxed development boots, append
`--direct-unsandboxed` and use a different output file. This runs the fixed local
probe without a worker sandbox. Use trusted builds only. Each JSON report records
the selected mode. Keep the two sets of timings separate.

Each round runs all configurations, reversing their order on alternate rounds.
After warm-up, the probe rotates through five cases in ten batches of 20 calls
each. The output gives the median of the per-round medians, the ratio to native,
and the number of rounds in which the new build beat the previous one. The JSON
retains all batch averages in ns/call and machine details. Timing excludes worker
startup. These figures do not measure boot time. Use a quiet machine for comparison
and report inconsistent results when the host is busy. Check I separately tests
metadata correctness and imposes no timing threshold.

### Darwin Shadow contention on Apple Silicon

```sh
python3 tests/perf/darwin_engine.py /path/to/new/vmia \
    --before /path/to/old/vmia --rounds 6 --out /tmp/vmia-engine.json
```

Four threads check the same mapped byte and call `fstat` while a writer toggles
the page between read-only and read-write. After one warmup batch the probe
records ten batches of 256 calls. Each batch reports elapsed time per call
(including loop and clock overhead) and the nearest-rank p99 of individual
calls. The driver reports the median of batch results per run, then the median
across runs. These end-to-end times include guest entry, lock contention, host
scheduling and protection changes. They cannot isolate write-lock wait time.
Check I uses the same fixture for correctness without per-call timestamps.

### Darwin IPC on Apple Silicon

```sh
python3 tests/perf/darwin_ipc.py /path/to/new/vmia \
    --before /path/to/old/vmia --rounds 10 --out /tmp/vmia-ipc.json
```

The driver uses the same interleaving, temporary layers and optional
`--direct-unsandboxed` mode as the metadata probe. Each sample is the average
of 32 round trips. A warm-up batch precedes the ten recorded batches. The
process case spawns a copy of the probe with a private Mach port. The thread case
uses a pthread. Both peers exchange a sequence number, first by Mach request
and send-once reply, then by two pipes. Spawn, thread creation, port allocation
and cleanup are outside the timed batches. Pipe timings include both I/O and
scheduling. Subtracting them from Mach timings does not isolate a scheduler cost.

`mach.local` sends and receives on one thread. After 2,048 more ports are created,
`mach.first` repeats the original exchange and `mach.last` exercises the newest
port. The probe then destroys and replaces the last port, verifies that its old
name is invalid, and checks the remaining rights. Check I uses `--check` to
exercise the same handoffs with fewer messages and verify close-on-exec.
The check repeats the process handoff after allocating the extra ports and
includes a train of 12 packets, longer than the default queue depth.
Add `--crowded` to the benchmark command to measure the process handoff
with those ports already allocated. This mode omits the thread case.
Two receivers share the exported port and reply to delayed requests from
the child. A receive then times out and a second thread sends locally to the
same port. These checks impose no performance thresholds. The longer Mach
test also checks a full
queue, receive-right transfers and process replacement.

```sh
sh tests/elf-runtime/darwin_abi_smoke.sh /path/to/vmia "$(mktemp -d)" mach
```

### FileIDTree RPC during Darwin boot

Record with `boot-darwin --record /absolute/path/to/boot.rec`. Read a window
while the system lsd is active, replacing 568 with the client PID from that
recording. The ring can wrap before login.

```sh
vmia trace timeline /absolute/path/to/boot.rec --json |
    python3 -B tests/perf/darwin_mach_rpc.py --pid 568 --id 17020
```

The tool joins request and reply transmissions by transaction and channel,
checks the server PID and requires the reply on the original task and syscall
with MIG ID 17120. It drops incomplete or ambiguous matches. The three
intervals cover send to server receive, server receive to reply send, and
reply send to client receive. They include scheduling and transport time.
For a unique direct wait, the reply interval splits into time to the wake
marker, reacquisition of runtime locks and remaining work through receive.
The nested ABI estimate starts at the later of the two matching
`sched.unblock` markers and includes tracing and scheduling overhead.
Using `--kind mach` omits these markers. Counts vary by stage. Compare
percentiles separately and check overwrites and gaps before drawing
conclusions. This trace does not isolate time spent inside a shared queue.

### Loads and stores of a Darwin program on Linux

`darwin_memory.c` is a static arm64 Mach-O program that needs no file of macOS. Its nine kernels
print the nanoseconds their best round took. Built as `tests/linux/run.sh` builds its Darwin programs:

```sh
zig cc -target aarch64-linux-musl -O2 -ffreestanding -fno-stack-protector -fno-sanitize=all -fno-pie \
    -nostdlib -static -Wl,--image-base=0x100010000 -Wl,-z,max-page-size=16384 \
    tests/perf/darwin_memory.c -o /tmp/darwin_memory.elf
python3 tests/linux/macho_static.py /tmp/darwin_memory.elf /tmp/darwin_memory && chmod +x /tmp/darwin_memory
taskset -c 2 vmia run --root / /tmp/darwin_memory
taskset -c 2 vmia run --debug no-direct-mmu --root / /tmp/darwin_memory   # through the software TLB
```

Run the two builds or settings in turns and keep each kernel's minimum: on a shared machine one
run differs from the next by more than most of the differences looked for.
