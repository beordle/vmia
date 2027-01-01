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
- Alpine's commands are symbolic links to `/bin/busybox`, and their targets are absolute. If your
  sandbox's `tar` refuses such links (some save each as a plain file that holds its target, and
  then `sh`, `ls` and the rest fail with `Permission denied`), let vmia unpack the archive: it
  unpacks tar itself and keeps the links inside the root (`core/util/archive.h`).

  ```sh
  VMIA_HOME=/tmp/vmia-home /tmp/vmia/vmia import /tmp/alpine.tar.gz
  export VMIA_TEST_ROOTFS=/tmp/vmia-home/images/default/rootfs   # the root the guest checks use
  ```

### A shell in the browser

```sh
ZIG=.../ziglang/zig sh runtime/tools/build_web.sh /tmp/alpine /tmp/web   # vmia.wasm, rootfs.pack, the page
node runtime/embed/web/serve.mjs /tmp/web                                # http://127.0.0.1:8080/
```

The page runs `vmia.wasm` in a Web Worker with a login shell on a terminal (xterm.js); any static
web server will do. `runtime/refactor/39-terminals.md` section 6 says what it is and what was tried.
`?gui=COMMAND` (words split at spaces; the default is a nested weston) makes the page a desktop
instead: the guest's Wayland windows on a canvas, drawn with WebGPU, WebGL2 or a 2D canvas,
whichever the browser has first (`runtime/refactor/40-display.md` section 4). The root file system
needs the program: Alpine's minirootfs has no Wayland client.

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
same file restores in the Windows x64 worker, and in the x86_64 slice of macOS's universal `vmia`
(Rosetta, or an Intel Mac; run on GitHub's hosted runners only, by `tests/release/macos_cross.sh`;
`tests/migrate/hosts.sh` carries one between hosts by hand) (`runtime/refactor/11-snapshot.md`,
"跨主机迁移").

### Options of `vmia run`

`vmia --help` lists them all; `runtime/refactor/31-cli.md` is the design.

| Option | Meaning |
| --- | --- |
| `--root DIR[:MODE]` | host directory that is the guest's `/`; MODE: `ro`, `immutable`, `cache=trust\|revalidate\|none`. A file is a rootfs pack (`tools/pack_rootfs.py`, supported on Linux, macOS and Windows): changes stay in memory, `:ro` is the pack alone |
| `--upper DIR` | writable upper directory over the root, directory or pack, which is then never written (overlay, `core/fs/root.h`) |
| `-v HOST:GUEST[:ro]` | a host directory inside the guest |
| `-w DIR`, `-e NAME[=VALUE]`, `--user UID[:GID]` | working directory, environment, identity |
| `--name NAME` | the name `vmia exec`, `vmia snapshot` and `vmia stop` find the instance by |
| `-t`, `--tty-size COLSxROWS` | a terminal for the guest: the caller's own, or where vmia makes one (WebAssembly) one of that size |
| `--cpu BASELINE\|host` | CPU the guest sees: `x86-64-v2`, `x86-64-v3-crypto`, …; default: the best named one the host has (WebAssembly: `x86-64-v2`, and nothing above `x86-64-v3-crypto`); `host` cannot be snapshotted for another machine |
| `--engine auto\|hv\|shadow` | execution engine: `auto` (host default), `hv` (Apple `Hypervisor.framework` M:N engine on macOS arm64), or `shadow` |
| `--isa aarch64` | x86-64 processes may run AArch64 code on their own threads through `/dev/vmia-isa` (x86-64 Linux hosts; `runtime/refactor/60-native-bridge.md`); without it the device is not there |
| `--egress SETTING` | `deny`, `socks5://HOST:PORT` or `http://HOST:PORT`; default is direct; on WebAssembly `wss://RELAY/`, a Wisp relay (`runtime/refactor/40-wisp.md`) |
| `-p HOST_PORT:GUEST_PORT` | publish a guest port on the host |
| `--serial HOST GUEST` | a host serial port (Linux `/dev/tty*`, macOS `/dev/cu.*`, Windows `COMn`) as the guest's `/dev/ttyUSBn` or `/dev/ttyACMn` |
| `--trace[=LIST]` | system call trace on stderr: all, or a list of `fs`, `net`, `mem`, `proc`, `sig`, `sync` |
| `--debug KEY[=VALUE]` | a debugging switch; `--debug help` lists them |
| `--debug gdb=PORT` | serve GDB/LLDB on 127.0.0.1:PORT; the guest waits before its first instruction (`gdb -ex "target remote 127.0.0.1:PORT"`, `lldb -o "gdb-remote 127.0.0.1:PORT"`; what is not there yet: `runtime/refactor/40-vdebug.md` section 4) |

The only environment variable vmia reads for itself is `VMIA_HOME`, its state directory (default `~/.vmia`):
the sockets of named instances and the translations kept between runs.

`vmia ps` lists the running instances that have a name, and `vmia stop NAME` ends one.
`vmia exec [-i] [-t] [-w DIR] [-e ...] [--user ...] NAME PROGRAM [ARG...]` starts one more process in a
named instance: it has no parent there and a session of its own, its
environment is built as `vmia run` builds one (not the instance's), stdin is `/dev/null` unless
`-i`, and its exit status is vmia's; `-t` gives it a terminal (run on Linux). On Windows it has run under wine
only (locally), and on macOS it is compiled only (`runtime/refactor/31-cli.md`, section 5.1). On Linux, images (but the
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
| macOS Apple Silicon | AArch64, and x86-64 through Rosetta; 32-bit ARM through the IR's JIT, compiled only (`runtime/refactor/58-aarch32.md` section 8; not with `--engine hv`) | `runtime/tools/build_macos.sh` (arm64 `vmia`, also its instances' worker), `runtime/tools/build_macos_rosetta.sh` (x86-64 `vmia`); needs Xcode. The release's archive is cross-built on Linux (`runtime/tools/build_macos_cross.sh`): one universal `vmia`, the two slices joined by `runtime/tools/macho_fat.py`; the arm64 slice starts its own x86_64 slice for an x86-64 guest (`host/darwin/launch.c`, `runtime/refactor/06-hosts.md` section 6.4.7). Rosetta hides AVX, AVX2, FMA and the rest from CPUID and runs no XSAVEOPT (macOS 26) or no XSAVE family at all (macOS 15): the x86_64 slice records what Rosetta executes (`host/darwin/rosetta_cpu.c`) and emulates the guest's XSAVE family, so the Linux default `x86-64-v3-crypto` snapshots restore there (`--debug shadow-emulate-xsave` forces the emulation on Linux) | the release is cross-built; CI runs it on GitHub's hosted `macos-15` and `macos-26` runners (VMs: `tests/release/macos_cross.sh` in `suites.yml` and `release.yml`): on `macos-15` AArch64 guests and the restores of the browser page's and the Linux default's snapshots have passed, some steps are still being fixed; never on a user's own Mac; the development suites (`moon run vmia:live-macos`) run on an M1 Max, by hand. CI compiles the Xcode build on `macos-15` (`ci.yml`, `macos-xcode`: compile only) |
| macOS Intel | x86-64; AArch64 through the IR's JIT (Alpine's busybox, on the same hosted runners) and 32-bit ARM (compiled only; `runtime/refactor/58-aarch32.md` section 8) | the same universal `vmia`: its x86_64 slice runs natively | run only by CI on GitHub's hosted `macos-15-intel` and `macos-26-intel` runners (VMs, the same `tests/release/macos_cross.sh`), where it is still being fixed; never on a physical Intel Mac; no development suite runs there |
| Windows x64 | x86-64; AArch64 and 32-bit ARM through the IR's JIT, under wine only so far (`runtime/refactor/58-aarch32.md` section 8) | `runtime/tools/build_windows.sh` (zig) | CI runs it on a real Windows machine on each push to main (the `windows` job of `suites.yml`): the guest smoke test (`tests/windows/native_smoke.py`) and migration between Linux, Windows and WebAssembly (`tests/migrate/across.py`). The runner is a service in Session 0, so it runs the engine-test build (`vmia-engine-test.exe`), which runs without the AppContainer as `--sandbox none` does: the default sandbox users get is not exercised there. Wine runs checks S, N and M locally, not in CI |
| Windows ARM64 | AArch64; 32-bit ARM through the IR's JIT (`runtime/refactor/58-aarch32.md` section 8) | `runtime/tools/build_windows.sh --arch aarch64` | links; has not been run |
| WebAssembly (Node, a browser page) | x86-64, on the IR interpreter: it executes all of x86-64-v3-crypto, so snapshots of the native default restore there, but its own guests see x86-64-v2 unless `--cpu` (`runtime/refactor/34-wasm.md` section 5.4) | `runtime/tools/build_wasm.sh` (zig) writes `vmia.wasm`; `runtime/embed/js/node.mjs` runs it; `runtime/tools/build_web.sh ROOTFS OUT` makes the page's static directory, `node runtime/embed/web/serve.mjs OUT` serves it | runs here in Node: check V (`tests/wasm/run.sh`) runs `busybox sh -c 'ls / \| wc -l'` and a few more against the native answers; the page runs a login shell on a terminal in headless Chromium (check H, `tests/web/run.sh`); outbound TCP and DNS through a Wisp relay (`--egress wss://...`; the page's default relay from `build_web.sh --wisp`, or `?wisp=`; Node relay `runtime/embed/wisp/server.mjs`, Cloudflare Worker `runtime/embed/wisp/cloudflare/`; no UDP but DNS; `runtime/refactor/40-wisp.md`); an iPhone (iOS 27.2.1, in an app's web view) runs it with code made ahead of time; Firefox and other devices not tried (`runtime/refactor/39-terminals.md` section 6, `39-aot.md` section 10.7) |
| iOS (in an app) | AArch64; 32-bit ARM on the IR's interpreter, compiled only (`runtime/refactor/58-aarch32.md` section 8) | check G (`ios-aarch64-worker`, a static library; `worker/ios_aarch64.h`) | compiles for aarch64-ios against zig's Darwin headers; runs in the iOS Simulator on a Mac (`moon run vmia:live-ios-sim`, by hand, not in CI); has not been run on a device, which needs the threaded tier (`runtime/refactor/06-hosts.md` section 6.4) |

Per-capability results: `tests/elf-runtime/BASELINE.md` and `tests/matrix/CAPABILITY_MATRIX.md`. There is no Android host. macOS and iOS are one
Darwin host (`host/darwin/`): what differs is what the host lets the worker do (create processes,
generate code), decided at run time (`host/darwin/host_abilities.h`), not `#if TARGET_OS_*`.

All runtime code lives under `runtime/` (the historical compatibility tree was archived at the
`legacy-archive` git tag).

The project's homepage, https://wisp.me/ and /zh/, is `website/` at the top of the repository, not
under `runtime/`: plain HTML and CSS built by `website/build.py`, served by its own Worker and
deployed by `.github/workflows/website.yml` on each change to `website/` and each release
(`website/README.md`; `runtime/refactor/51-release.md`, section 4.3). It holds no runtime code, so
`sources.txt` and `tools/check_layout.sh` do not cover it; checks A (`tests/website/test_home.py`)
and H (`tests/website/home.mjs`) do.

## Layout of `runtime/`

| Directory | Owns | May not |
| --- | --- | --- |
| `core/` | Linux's semantics: tasks, signals, descriptors, file systems, sockets, terminals (`core/tty/`, `refactor/39-terminals.md`), memory, snapshots, FUSE | include a host's system headers |
| `personality/` | another system's programs over core's kernel (`personality/darwin/`: Mach, BSD calls, IOKit, the user-space services macOS programs need; `refactor/48-personality.md`) | be included by `core/`, which asks it through `core/personality.h`, `core/policy.h` and `core/snapshot/personality.h`; repeat what `core/` does |
| `abi/` | guest ABIs (AArch64, x86-64): structures, signal frames, CPU model | |
| `arch/` | instruction translators | know a host |
| `recompiler/` | functions out of the IR's blocks, those no run called found in the code, the data and the file's unwind table, the cases of a switch read from its table as far as the check before it lets through, the program they make (control-flow edges, call graph, what each function does to the state), each function's values in SSA form (which write each read of a register reads, and which values are needed given who may look at the state), where the stack pointer is, which registers a function keeps and which cells of its frame nobody else can see (both checked against the run), which registers it takes and gives, how many of their bits are read and which are addresses (a run's values saying which are not), which objects of its frame are records and arrays, which records the program reaches through addresses it holds (a reading, by the code alone: the fields each function reaches, itself and through its callees; in the text to be read a load or store through such an address is the field, and one at a constant address a variable or an array's element), and their C, for decompilation first (`refactor/63-recompiler.md`): so far each IR operation one statement, the guest's registers bytes of its state or C variables, the flags computed in place, where they are needed, or (written from the values) only where somebody reads them, a value used once written where it is used, loops, conditionals and (to be read) switches as C's, the blocks written from the entry down the dominators and short ending blocks again where they are jumped to, saved registers and local cells nobody else can see kept off the stack, what a callee is not said to take or give made unreadable, compiled functions calling each other directly, each checked beside the interpreter, failed accesses included (`tests/recompiler/`, check X), and the same written once more to be read (indented, values numbered, a load read once written where it is read, no label nobody jumps to), without what is only there to run it and, where the frame is known whole, without a stack pointer (the frame's objects by name) and without what nobody reads; that text compiles into a program of its own, with no machine code of the guest's and no VMIA (`tests/recompiler/rc_alone.c`; x86-64 Linux, static, one thread, no signal handlers) | know a front end, an engine, the kernel or a host: code and run-time facts come through `RcSource` |
| `engine/shadow/` | the shadow translation engines, host primitives behind a table of callbacks | |
| `host/<os>/` | everything that depends on a host (`posix`, `linux`, `darwin`, `win32`, `wasm`) | hold Linux semantics |
| `worker/` | one file per host and guest architecture that assembles a guest process from a `RunSpec` | read the command line or the environment |
| `cli/` | the `vmia` command: `command.c` parses the arguments into a `RunSpec` (`core/instance/run_spec.h`), the same on every host | know a host |
| `display/` | the Wayland compositor every host shares (`wayland.c`), its runners on a host's sockets (`wayland_posix.c`) or the instance's (`wayland_kernel.c`), and each host's display (`display_cocoa.m`, `display_wasm.c`); `refactor/40-display.md` | hold Linux semantics: the runner on the instance's sockets uses core's |
| `embed/js/` | the JavaScript embedder of `vmia.wasm`: `vmia.mjs` for any JavaScript host, `node.mjs` for Node | hold anything but loading the module and wiring its streams |
| `embed/wisp/` | Wisp: the protocol, the client that is `vmia.wasm`'s network, a Node relay, a Cloudflare Worker relay (`cloudflare/`) | know Linux's socket semantics (they are `core/net`'s) |
| `embed/web/` | the browser page: `page.mjs` (the terminal, on the main thread), `worker.mjs` (vmia in a Web Worker), `translator.mjs` and `store.mjs` (code made ahead of time translated in the page and kept in IndexedDB, `refactor/39-aot.md` section 10), `serve.mjs` (a development server, Node only), `probe/` (a page that says which WebAssembly calls a browser dies on, `refactor/39-aot.md` section 10.7) | hold what `vmia.mjs` can do for every JavaScript host |
| `third_party/` | upstream code vendored unchanged, each with an `UPSTREAM.txt` saying where from and how to update it: zstd's decoder, Mbed TLS, a subset of SoftFloat 3e (`arch/x86_64`'s x87), xterm.js (the page's terminal) | be edited: its own unit beside it includes it |

The command line is one program on every host (`runtime/refactor/31-cli.md`): `cli/main.c`, with
each host behind `core/instance/launch.h`. On macOS `vmia` is also the worker of its instances
(`host/darwin/launch.c`, `instance_role`), started with a start record (`core/instance/worker_start.h`)
and no environment; what macOS does not take yet (images, `--gui`) it
refuses, and 31-cli.md lists.

`runtime/sources.txt` lists every compilation unit; a new `.c` file must be added there.
`tools/check_layout.sh` enforces the include directions above.

Designs live in `runtime/refactor/` (mostly Chinese). Start with `ARCHITECTURE.md` and
`23-roadmap.md`; `90-known-defects.md` lists what is known to be wrong, and `TODO.md` what is
yet to be verified, added or looked into. Read the design of the
area before changing it, and update it in the same commit when the code departs from it.

## Checks

Local development and GitHub Actions CI share one unified task runner: **moon** (`moon.yml`,
`curl -fsSL https://moonrepo.dev/install/moon.sh | bash -s -- 2.6.8`).

```sh
moon run vmia:check-quick        # layout + core/gles ASan units + JS syntax + dual-arch guest GLES
moon run vmia:build-all          # parallel cross-compile of all host targets (incl. vmia-mt.wasm)
moon run vmia:live-wasm-node     # vmia.wasm in Node (smoke + fork+exec + threads + self-migrate)
moon run vmia:live-wasm-mt-node  # vmia-mt.wasm in Node worker_threads (nproc>1 + fork+exec + 4-thread M:N)
moon run vmia:live-macos         # full local macOS suite (shadow + hv + Rosetta + GPU/Audio/GUI/pack/migrate)
moon run vmia:ci-linux           # exact GitHub Actions Linux CI suite (check-quick + check_build + sanitizers + leaks + static analysis + fuzzing + wasm/wasm-mt)
moon run vmia:ci-macos           # exact GitHub Actions macOS CI suite (headless shadow/rosetta + wasm/wasm-mt)
moon run vmia:ci-wine            # the Windows worker under wine (S, N, M), locally
moon run vmia:ci-go              # exact GitHub Actions Go preemption & stress suite (U)
```

CI is split by whether a check's result depends on the machine (`runtime/refactor/53-merge-queue.md`,
section 6). `.github/workflows/ci.yml` runs, on GitHub's hosted runners, for every push to main,
every pull request (forks' included) and every queue candidate, what depends on the CPU and the
kernel: E, X and L, and beside them the quick machine-independent checks a fork's pull request must
not skip (A, B, C, D, G, W, R), in seven jobs at once: `A,B,C,D,E,R`, `G,W`, `X`, and L in four
shards (`LINUX_TEST_SHARD=I/N`, `tests/linux/shard.sh`); `linux` passes when they all did. On
`ubuntu-24.04-arm` it runs E, X, L (one job) and V (another) as `check_build.sh` does on an AArch64
Linux host (L there is the Linux AArch64 worker's guests, `tests/linux/aarch64.sh`); those jobs do
not gate yet. GitHub runs at most 20 hosted jobs at once for the whole repository, so a pull request
gets 11 jobs, and a newer push to it cancels its older run (never a run of main or of the queue). Once a day it runs the same
on ubuntu-22.04, ubuntu-24.04 and ubuntu-24.04-arm, gating nothing. Everything else (V on
x86-64, sanitizers and leaks, the external suites, the Windows runner, migration) runs on the
project's own runners only.

main changes only through pull requests (`runtime/refactor/53-merge-queue.md`): push a branch of
this repository, open a pull request into main and enable auto-merge. `runtime.yml` runs its suites
(Linux, Go, the Windows runner, migration; it calls `suites.yml`) on the pull request's merge with
main and `ci.yml` runs on GitHub's runners; main moves only when the required checks (`merge queue`,
`linux`) pass. Locally, check A and the letters of what you changed are enough before the pull
request. The project's runners are shared with other projects, and their job-start hook
(`.github/runner/guard.sh`, installed by the host's administrator) runs only reviewed code: the
maintainer's pull requests from this repository's branches, pushes to main, a manual run on main,
the nightly schedules on main and release tags. The macOS jobs run after the commit is on main.
What users install follows release tags, not main: a `v*` tag publishes the GitHub Release and
deploys play.wisp.me from the same tag, each night's prerelease `nightly` is main's newest commit
whose suites passed, and a user-visible change adds a line to `CHANGELOG.md`'s `[Unreleased]`
(`runtime/refactor/51-release.md`, sections 4 and 5.1).
`.github/workflows/regression.yml` (the suites on any branch, tag or commit) is refused by that hook.

Underlying scripts (still usable directly when running a single letter or sanitizer):

```sh
sh runtime/tools/check_build.sh              # the checks the changed paths call for
sh runtime/tools/check_build.sh --all-quick  # everything builds on every host, unit tests, Linux guests
sh runtime/tools/check_build.sh --only L     # one letter; the script's header explains each
sh runtime/tools/check_build.sh --only H     # the browser page in headless Chromium (Playwright, when there)
```

- Memory errors. The core unit tests run under AddressSanitizer (double frees, uses after free,
  overflows) and its leak checker; every `*_init` there needs its `*_destroy` before the test ends.
  The worker cannot run under AddressSanitizer (its shadow memory lies in the guest's arena), so
  check K builds it with LeakSanitizer alone (`SANITIZE=leak`, clang with `libclang-rt-18-dev`:
  GCC 13's deadlocks in a forked child) and fails when any guest process leaks, then with
  UndefinedBehaviorSanitizer (`SANITIZE=undefined`, which has no shadow memory) and fails on any
  report. `tests/leak/run.sh` and `tests/ubsan/run.sh` say what they cover and what they cannot.
- Untrusted input. The parsers of what others send (snapshots, which the browser page shares by
  link, rootfs packs, tar/gzip/zstd archives, ELF files, HTTP responses) are fuzzed with libFuzzer
  under AddressSanitizer and UBSan: check F (`tests/fuzz/run.sh`, `runtime/refactor/54-fuzzing.md`).
  A parser fix comes with its input in `tests/fuzz/regressions.py`.

- Most checks beyond the unit tests need zig 0.15.2 (`pip install ziglang==0.15.2`, then
  `ZIG=.../ziglang/zig`), which builds the Linux worker against musl, cross-compiles the macOS and
  Windows workers and builds the guest test programs. `WORKER_CC=cc` builds the Linux worker
  with glibc instead, in `tests/linux/run.sh` and `tests/perf/bench.py`; check K's leak-checking
  worker is glibc's (`CC=clang`). Set `VMIA_TEST_ROOTFS=/tmp/alpine` for the guest checks; it
  must have Alpine's symbolic links (see above: `vmia import` when `tar` will not make them). L
  also drives the debugger's server with lldb (`tests/vdebug/run.sh`) and says so when it skips it.
- Checks that run the Windows worker (S, N, M) need wine and are skipped without it; CI no longer
  uses wine. CI runs the Windows worker on Windows itself instead (the `windows` job of
  `suites.yml`): zig stages it on the Linux runner (`tests/windows/native_stage.sh`),
  `tests/windows/native_smoke.py` runs the guest smoke test on the Windows runner against
  `tests/windows/smoke_expected_failures_native.txt`, and `tests/migrate/across.py` carries a running
  guest between Linux, Windows and WebAssembly in six directions. That runner is a service in
  Session 0: it runs `vmia-engine-test.exe`, without the AppContainer (as `--sandbox none`), so the
  default sandbox is not exercised. N and M have no native run yet.
- Static analysis: check J (`tools/static_analysis.sh`, `runtime/refactor/55-static-analysis.md`)
  runs the Clang Static Analyzer and clang-tidy (the checks of `.clang-tidy`) over the Linux
  worker and the core unit tests, and fails on any finding. A false positive gets the narrowest
  honest suppression: an `assert` of the invariant the analyzer cannot see, or
  `NOLINT(check): reason` for clang-tidy; there is no baseline to add to.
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
- **Settings come from the command line, never the environment.** The command line puts what
  the instance is into `RunSpec` (`core/instance/run_spec.h`); a debugging switch is
  `--debug KEY[=VALUE]`, declared in a table by the layer that reads it (`core/util/debug_options.h`)
  and listed by the worker that assembles that layer. Do not add a `getenv` for a setting. Every variable
  still read is a line of `runtime/tools/environment_known.txt`, and check A fails on a read
  without one: facts of the host (`HOME`, `TMPDIR`, the proxy variables `vmia` honours), and
  macOS's display until `--gui` comes (`runtime/refactor/31-cli.md`, section 3), which only
  shrinks. No worker reads any: macOS's get a start record (`core/instance/worker_start.h`).
- **A feature arrives with its check and its design.** Its test runs in a letter of
  `runtime/tools/check_build.sh` (and the script's table of scenarios names the letter for its
  paths); its design is a section of `runtime/refactor/`, with what is not done and what was not
  run; its writable globals have a scope in `runtime/tools/globals.txt`, and what belongs to one
  guest process or one engine is a field of that object, not a global. A check that cannot run
  here says that it skipped and why; it never passes in silence.
- **A section of `sources.txt` links what its code needs.** Code that needs a host primitive is
  not put in a section that tests or tools link without a host: it gets a section of its own,
  listed by the targets that have a host (as `shadow-debug` is).
- Build with `-Wall -Wextra -Werror`; no committed executables; no new dependencies without a
  design note.
- Commit subjects are `area: what changed`, with measurements in the body when the change is
  about speed.

## Known sharp edges

- Process creation is the slowest thing the runtime does (fork about 10×, fork+exec about 20×
  native on Linux); shell-heavy workloads show it.
- A snapshot is refused while the instance has a FUSE mount, a shared mapping of a host file (a
  glibc program may map its gconv cache so: under `--root /` on such a host), an AF_UNIX socket it
  cannot carry (descriptors in flight in it, connections not yet accepted) or a file of the GPU's
  drivers open or mapped shared (a private mapping, as `dlopen` leaves, is saved as memory), and of a guest that sees the host's own CPU (`--cpu host`) unless
  `vmia snapshot --same-cpu`. Pseudo-terminals are saved with their line state (`run -t`, the
  browser page's shell: its Push Back restores natively with `vmia restore`;
  `runtime/refactor/11-snapshot.md`).
- The guest runs with the invoking user's permissions. The Linux worker is for trusted programs;
  it is not a security boundary.
