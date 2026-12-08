# VMIA for agents

VMIA runs unmodified Linux ELF programs as ordinary user processes on Linux, macOS and Windows,
with no virtual machine, no container runtime and no administrator rights. A user-mode worker
translates the guest's code and implements Linux's system calls itself on top of the host.

This file is the shortest path from a fresh clone to a running guest, and the rules for changing
the code. `README.md` is the user's view; `runtime/README.md` is the developer's.

## Run a Linux program in two minutes (x86-64 Linux host)

Needs a C compiler for musl and curl: vmia is linked static against musl. The build takes zig cc
first (one pinned toolchain, 0.15.2, with musl in it: `pip install ziglang==0.15.2` or a release
tarball, then `ZIG=.../zig`, or zig on PATH); without it, Alpine's own `cc` or musl-gcc
(`apt install musl-tools`). Every command below was run as written.

```sh
sh runtime/tools/build_linux.sh /tmp/vmia                 # writes /tmp/vmia/vmia; CC=cc builds a glibc one

curl -fsSL -o /tmp/alpine.tar.gz \
  https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/x86_64/alpine-minirootfs-3.21.3-x86_64.tar.gz
echo "1a694899e406ce55d32334c47ac0b2efb6c06d7e878102d1840892ad44cd5239  /tmp/alpine.tar.gz" | sha256sum -c -
mkdir /tmp/alpine && tar -xzf /tmp/alpine.tar.gz -C /tmp/alpine

/tmp/vmia/vmia run --root /tmp/alpine /bin/busybox cat /etc/alpine-release   # 3.21.3
/tmp/vmia/vmia run --root /tmp/alpine /bin/busybox sh -c 'ls / | wc -l'
/tmp/vmia/vmia run --root / /bin/echo hello               # the host's own files
```

- `--root DIR` is the guest's `/`; the program is a path inside it, not a host path. Options go
  before the program; everything after it is the program's.
- The guest does not inherit the caller's environment: it starts with `PATH`, `HOME`, `LANG` and
  `TERM` of its own. `-e NAME=VALUE` sets a variable, `-e NAME` passes the caller's on, and
  `--env-host` starts from the caller's whole environment.
- Exit status 125 is vmia's own failure (for example the program was not found), 2 a command line
  it does not understand; any other status is the guest's.
- Alpine's commands are symbolic links to `/bin/busybox`. If your sandbox's `tar` refuses to
  create links, call `/bin/busybox APPLET` directly, as above.

### Snapshot a running process and resume it

```sh
/tmp/vmia/vmia run --name app --root /tmp/alpine /bin/busybox sh -c \
  'i=0; while :; do i=$((i+1)); [ $((i % 2000000)) = 0 ] && echo tick $i; done' &
sleep 3
/tmp/vmia/vmia snapshot --exit app /tmp/app.snap           # the process is saved, then exits
wait
/tmp/vmia/vmia restore --root /tmp/alpine /tmp/app.snap    # counts on from where it stopped
```

`--name` is what `vmia snapshot` finds the instance by. A snapshot needs a named CPU baseline, so
that it can resume on another machine: the default is the best named baseline this host has whole
(`x86-64-v3-crypto` on most machines), and of a guest started with `--cpu host` `vmia snapshot`
needs `--same-cpu`. Without `--exit` the process runs on after the snapshot. When no snapshot can
be taken, `vmia snapshot` says why (`no snapshot: ...`), exits 1, and the process runs on. The
same file restores in the Windows x64 worker (`runtime/refactor/11-snapshot.md`, "跨主机迁移").

### Options of `vmia run`

`vmia --help` lists them all; `runtime/refactor/31-cli.md` is the design.

| Option | Meaning |
| --- | --- |
| `--root DIR[:MODE]` | host directory that is the guest's `/`; MODE: `ro`, `immutable`, `cache=trust\|revalidate\|none`. A file is a rootfs pack (`tools/pack_rootfs.py`; not on macOS yet): changes stay in memory, `:ro` is the pack alone |
| `--upper DIR` | writable upper directory over the root, directory or pack, which is then never written (overlay, `core/fs/root.h`) |
| `-v HOST:GUEST[:ro]` | a host directory inside the guest |
| `-w DIR`, `-e NAME[=VALUE]`, `--user UID[:GID]` | working directory, environment, identity |
| `--name NAME` | the name `vmia exec`, `vmia snapshot` and `vmia stop` find the instance by |
| `--cpu BASELINE\|host` | CPU the guest sees: `x86-64-v2`, `x86-64-v3-crypto`, …; default: the best named one the host has; `host` cannot be snapshotted for another machine |
| `--egress SETTING` | `deny`, `socks5://HOST:PORT` or `http://HOST:PORT`; default is direct |
| `-p HOST_PORT:GUEST_PORT` | publish a guest port on the host |
| `--serial HOST GUEST` | a host serial port (Linux `/dev/tty*`, macOS `/dev/cu.*`, Windows `COMn`) as the guest's `/dev/ttyUSBn` or `/dev/ttyACMn` |
| `--trace[=LIST]` | system call trace on stderr: all, or a list of `fs`, `net`, `mem`, `proc`, `sig`, `sync` |
| `--debug KEY[=VALUE]` | a debugging switch; `--debug help` lists them |

The only environment variable vmia reads for itself is `VMIA_HOME`, its state directory (default `~/.vmia`):
the sockets of named instances and the translations kept between runs.

`vmia ps` lists the running instances that have a name, and `vmia stop NAME` ends one.
`vmia exec [-i] [-w DIR] [-e ...] [--user ...] NAME PROGRAM [ARG...]` starts one more process in a
named instance, as `docker exec` does: it has no parent there and a session of its own, its
environment is built as `vmia run` builds one (not the instance's), stdin is `/dev/null` unless
`-i`, and its exit status is vmia's. `-t` is not there yet; on Windows it has run under wine
only, and on macOS it is compiled only (`runtime/refactor/31-cli.md`, section 5.1). On Linux, images (but the
default environment's) are not there yet: vmia says so and exits.

`vmia run -d` returns once the first process is about to run its program, printing the instance's
name (`vmia-` and 12 hex digits without `--name`); the guest's stdin is empty and its output, with
vmia's own, goes to `$VMIA_HOME/logs/NAME.log`. A failure before that is the command's: the log
goes to stderr with the status (section 5.2). Windows: under wine only; macOS: compiled only.

### The default environment: `vmia shell`

```sh
/tmp/vmia/vmia                                   # a login shell (/bin/sh -l) in /root
/tmp/vmia/vmia shell -- apk add tree             # a command; names are looked up in the guest's PATH
/tmp/vmia/vmia shell tree --version              # the package is still there
```

`vmia shell` is `vmia run --root $VMIA_HOME/images/default/rootfs:ro --upper $VMIA_HOME/packages
-v $VMIA_HOME/home:/root -w /root` and takes `run`'s options but `--root` and `--upper`
(`runtime/refactor/31-cli.md` section 2.1). On first use it fetches the Alpine 3.21.3 minirootfs
over HTTPS itself (`core/fetch/`: HTTP/1.1 and Mbed TLS, certificates trusted as the host trusts
them; `HTTPS_PROXY`, `NO_PROXY`, `SSL_CERT_FILE` and `SSL_CERT_DIR` are honoured, see
`runtime/refactor/34-fetch.md`) and checks its SHA-256. vmia unpacks archives itself (`core/util/archive.h`:
tar, plain or compressed with zstd or gzip; zstd's decoder, like Mbed TLS, is vendored in `runtime/third_party/`),
never through a symbolic link. Offline, install the image from a file instead:
`vmia import /tmp/alpine.tar.gz` (or `.tar.zst`). Tests do not use the network:
they point `images/default/rootfs` at `VMIA_TEST_ROOTFS`. On Windows the image is not fetched yet.

## What runs where

| Host | Guest | How to build | State |
| --- | --- | --- | --- |
| Linux x86-64 | x86-64 | `runtime/tools/build_linux.sh` | runs here as `vmia`; the reference for every other host |
| macOS Apple Silicon | AArch64, and x86-64 through Rosetta | `runtime/build.sh` (arm64 `vmia` and its worker bundle), `runtime/build_rosetta_macos.sh` (x86-64 `vmia`); needs Xcode | runs on a Mac only; from Linux it can be compiled, not run |
| Windows x64 | x86-64 | `runtime/tools/build_windows.sh` (zig) | runs under wine from Linux; native Windows results are not recorded yet |
| Windows ARM64 | AArch64 | `runtime/tools/build_windows.sh --arch aarch64` | links; has not been run |
| iOS (in an app) | AArch64 | check G (`ios-aarch64-worker`, a static library; `worker/ios_aarch64.h`) | compiles for aarch64-ios against zig's Darwin headers; has not been run, and needs the threaded tier to run on a device (`runtime/refactor/06-hosts.md` section 6.4) |

Per-capability results: `tests/elf-runtime/BASELINE.md`. There is no Android host. macOS and iOS are one
Darwin host (`host/darwin/`): what differs is what the host lets the worker do (create processes,
generate code), decided at run time (`host/darwin/host_abilities.h`), not `#if TARGET_OS_*`.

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
| `worker/` | one file per host and guest architecture that assembles a guest process from a `RunSpec` | read the command line or the environment |
| `cli/` | the `vmia` command: `command.c` parses the arguments into a `RunSpec` (`core/instance/run_spec.h`), the same on every host | know a host |
| `display/` | the macOS Wayland compositor (not linked into `vmia` yet) | be part of a worker |
| `third_party/` | upstream code vendored unchanged (zstd's decoder, Mbed TLS), each with an `UPSTREAM.txt` saying where from and how to update it | be edited: its own unit beside it includes it |

The command line is one program on every host (`runtime/refactor/31-cli.md`): `cli/main.c`, with
each host behind `core/instance/launch.h`. On macOS `vmia` is also the worker of its instances
(`host/darwin/launch.c`, `instance_role`), started with a start record (`core/instance/worker_start.h`)
and no environment; what macOS does not take yet it refuses, and 31-cli.md lists.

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
  `ZIG=.../ziglang/zig`), which builds the Linux worker against musl, cross-compiles the macOS and
  Windows workers and builds the guest test programs. `WORKER_CC=cc` builds the Linux worker
  with glibc instead, in `tests/linux/run.sh` and `tests/perf/bench.py`; check K's leak-checking
  worker is glibc's (`CC=clang`). Set `VMIA_TEST_ROOTFS=/tmp/alpine` for the guest checks.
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
- A snapshot is refused while the instance has a FUSE mount, another process or an AF_UNIX socket,
  and of a guest that sees the host's own CPU (`--cpu host`) unless `vmia snapshot --same-cpu`.
- The guest runs with the invoking user's permissions. The Linux worker is for trusted programs;
  it is not a security boundary.
