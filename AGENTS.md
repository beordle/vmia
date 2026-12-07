# VMIA for agents

VMIA runs unmodified Linux ELF programs as ordinary user processes on Linux, macOS and Windows,
with no virtual machine, no container runtime and no administrator rights. A user-mode worker
translates the guest's code and implements Linux's system calls itself on top of the host.

This file is the shortest path from a fresh clone to a running guest, and the rules for changing
the code. `README.md` is the user's view; `runtime/README.md` is the developer's.

## Run a Linux program in two minutes (x86-64 Linux host)

Needs only a C compiler and curl. Every command below was run as written.

```sh
sh runtime/tools/build_linux.sh /tmp/vmia                 # about 20 s; writes /tmp/vmia/elfrun-linux

curl -fsSL -o /tmp/alpine.tar.gz \
  https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/x86_64/alpine-minirootfs-3.21.3-x86_64.tar.gz
echo "1a694899e406ce55d32334c47ac0b2efb6c06d7e878102d1840892ad44cd5239  /tmp/alpine.tar.gz" | sha256sum -c -
mkdir /tmp/alpine && tar -xzf /tmp/alpine.tar.gz -C /tmp/alpine

ELFRUN_ROOT=/tmp/alpine /tmp/vmia/elfrun-linux /bin/busybox cat /etc/alpine-release   # 3.21.3
ELFRUN_ROOT=/tmp/alpine /tmp/vmia/elfrun-linux /bin/busybox sh -c 'ls / | wc -l'
/tmp/vmia/elfrun-linux /bin/echo hello                    # no ELFRUN_ROOT: the host's own files
```

- `PROGRAM` is a path inside the guest's root (`ELFRUN_ROOT`), not a host path.
- Exit status 125 is the worker's own failure (for example the program was not found); any other
  status is the guest's.
- Alpine's commands are symbolic links to `/bin/busybox`. If your sandbox's `tar` refuses to
  create links, call `/bin/busybox APPLET` directly, as above.

### Snapshot a running process and resume it

```sh
ELFRUN_CPU=x86-64-v2 ELFRUN_ROOT=/tmp/alpine ELFRUN_CONTROL=/tmp/app.ctl \
  /tmp/vmia/elfrun-linux /bin/busybox sh -c \
  'i=0; while :; do i=$((i+1)); [ $((i % 2000000)) = 0 ] && echo tick $i; done' &
sleep 3
echo "snapshot-exit /tmp/app.snap" > /tmp/app.ctl          # the process saves itself and exits
wait
ELFRUN_ROOT=/tmp/alpine /tmp/vmia/elfrun-linux --restore /tmp/app.snap   # counts on from where it stopped
```

A snapshot needs a named CPU baseline, so that it can resume on another machine. The default is
the best named baseline this host has whole (`x86-64-v3-crypto` on most machines); with
`ELFRUN_CPU=host` the worker answers `no snapshot:` with the reason and the process runs on. The same
file restores in the Windows x64 worker (`runtime/refactor/11-snapshot.md`, "跨主机迁移").

### Worker environment

| Variable | Meaning |
| --- | --- |
| `ELFRUN_ROOT` | host directory that is the guest's `/` |
| `ELFRUN_ROOT_UPPER` | writable upper directory over a read-only root (overlay) |
| `ELFRUN_CPU` | CPU the guest sees: `x86-64-v2`, `x86-64-v3-crypto`, …, or `host` (no snapshots); default: the best named one the host has |
| `ELFRUN_CONTROL` | FIFO that takes `snapshot FILE` and `snapshot-exit FILE` |
| `ELFRUN_EGRESS` | `deny`, `socks5://HOST:PORT` or `http://HOST:PORT`; default is direct |
| `ELFRUN_TRACE` | system call trace on stderr: `all`, or a list of `fs`, `net`, `mem`, `proc`, `sig`, `sync` |

## What runs where

| Host | Guest | How to build | State |
| --- | --- | --- | --- |
| Linux x86-64 | x86-64 | `runtime/tools/build_linux.sh` | runs here; the reference for every other worker |
| macOS Apple Silicon | AArch64, and x86-64 through Rosetta | `runtime/build.sh`, `runtime/macos/build_cli.sh` (needs Xcode) | runs on a Mac only; from Linux it can be compiled, not run |
| Windows x64 | x86-64 | `runtime/tools/build_windows.sh` (zig) | runs under wine from Linux; native Windows results are not recorded yet |
| Windows ARM64 | AArch64 | `runtime/tools/build_windows.sh --arch aarch64` | links; has not been run |

Per-capability results: `tests/elf-runtime/BASELINE.md`. There is no iOS or Android host.

Two trees exist. `runtime/` is the current runtime, and all new work goes there. `runtime/legacy/`
is the compatibility runtime behind the packaged desktop builds in `README.md` (the `vmia`
single-file executables, the macOS app, the S3 restore); change it only when the task is about
those.

## Layout of `runtime/`

| Directory | Owns | May not |
| --- | --- | --- |
| `core/` | Linux's semantics: tasks, signals, descriptors, file systems, sockets, memory, snapshots, FUSE | include a host's system headers |
| `abi/` | guest ABIs (AArch64, x86-64): structures, signal frames, CPU model | |
| `arch/` | instruction translators | know a host |
| `engine/shadow/` | the shadow translation engines, host primitives behind a table of callbacks | |
| `host/<os>/` | everything that depends on a host (`posix`, `linux`, `darwin`, `win32`) | hold Linux semantics |
| `worker/` | one file per worker build that assembles a guest process | |
| `cli/`, `display/` | the macOS `vmia` command and its Wayland compositor | be part of a worker |

`runtime/sources.txt` lists every compilation unit; a new `.c` file must be added there.
`tools/check_layout.sh` enforces the include directions above.

Designs live in `runtime/refactor/` (mostly Chinese). Start with `ARCHITECTURE.md` and
`23-roadmap.md`; `90-known-defects.md` lists what is known to be wrong. Read the design of the
area before changing it, and update it in the same commit when the code departs from it.

## Checks

```sh
sh runtime/tools/check_build.sh              # the checks the changed paths call for
sh runtime/tools/check_build.sh --all-quick  # everything builds on every host, unit tests, Linux guests
sh runtime/tools/check_build.sh --only L     # one letter; the script's header explains each
sh tests/core/run.sh /tmp/unit               # core unit tests alone
CC=gcc CFLAGS='-fsanitize=address,undefined -fno-sanitize-recover=all' \
  sh tests/core/run.sh /tmp/unit-asan        # the same under ASan, UBSan and LeakSanitizer
sh runtime/tools/check_build.sh --only K     # leaks of the Linux worker: L's guests, LeakSanitizer build
```

- Memory errors. The core unit tests run under AddressSanitizer (double frees, uses after free,
  overflows) and its leak checker; every `*_init` there needs its `*_destroy` before the test ends.
  The worker cannot run under AddressSanitizer (its shadow memory lies in the guest's arena), so
  check K builds it with LeakSanitizer alone (`SANITIZE=leak`, clang with `libclang-rt-18-dev`:
  GCC 13's deadlocks in a forked child) and fails when any guest process leaks.
  `tests/leak/run.sh` says what it covers and what it cannot.

- Most checks beyond the unit tests need zig 0.15.2 (`pip install ziglang==0.15.2`, then
  `ZIG=.../ziglang/zig`), which cross-compiles the macOS and Windows workers and builds the guest
  test programs. Set `ELFRUN_TEST_ROOTFS=/tmp/alpine` for the guest checks.
- Checks that run the Windows worker (S, N, M) need wine and are skipped without it.
- Performance: `tests/perf/README.md`; committed runs are in `tests/perf/results/`. Report a
  performance change as a ratio to native from an interleaved run, with the machine it ran on.

## Rules for changes

- **Semantics go in `core/`, once.** A fix that is right for Linux's behaviour belongs to every
  host; do not patch one worker. A host supplies primitives, not policy.
- **The native Linux run is the oracle.** Write the guest test first, see it pass natively and
  fail under the worker, then fix.
- **Say what was not verified.** macOS and native Windows cannot be run from a Linux container:
  state "compiled only" rather than implying a result.
- **No workarounds for one program.** If an application needs something, implement the Linux
  interface it uses.
- Build with `-Wall -Wextra -Werror`; no committed executables; no new dependencies without a
  design note.
- Commit subjects are `area: what changed`, with measurements in the body when the change is
  about speed.

## Known sharp edges

- Process creation is the slowest thing the runtime does (fork about 10×, fork+exec about 20×
  native on Linux); shell-heavy workloads show it.
- A snapshot is refused while the instance has a FUSE mount, and under `ELFRUN_CPU=host`.
- The guest runs with the invoking user's permissions. The Linux worker is for trusted programs;
  it is not a security boundary.
