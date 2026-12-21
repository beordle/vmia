# External conformance suites and the compatibility matrix

Purpose: measure the runtime against Linux with test suites that other people wrote, the way gVisor
runs its syscall tests on runsc and on native Linux, Starnix runs LTP and gVisor's tests against
Fuchsia with per-target expectation files, Wine keeps `todo_wine` beside its tests, and FreeBSD's
Linuxulator runs LTP. The upstream tests are the specification. We build them as ordinary Linux
guest ELFs, run them on Linux itself and on each of our backends, and record which cases differ.

This document is the design. Status: **phase 2 (built)**: the vendored trees, both bridges, the
runner, check letter `U`, `nightly.sh` and the first baseline exist. Where the code settled a
detail differently from the text below, "Phase 2 notes" at the end says so.

## Decisions at a glance

| Question | Decision |
| --- | --- |
| Where upstream code lives | `tests/external/<component>/upstream/`, a verbatim copy, pruned by include/exclude rules recorded in `UPSTREAM.txt` |
| How it gets there | `tests/external/import.py`, which fetches a pinned release or commit, applies the rules and records a tree digest; `import.py --check` proves `upstream/` is unmodified |
| Local changes | None inside `upstream/`, and **no patch files**. The bridge owns every adaptation: build configuration, the build-system services it replaces, and the case list. A test that cannot work is an expectation entry, never an edit |
| Suites | 1. LTP `testcases/kernel/syscalls`. 2. gVisor `test/syscalls`, with googletest, abseil and Google Benchmark. Later: Python's regrtest subset and declarative real-application cases on Alpine/Debian root file systems |
| How LTP builds | LTP's own generated `configure` and Makefiles, out of tree, with `zig cc` as the cross compiler |
| How gVisor builds | The bridge evaluates gVisor's Bazel `BUILD` files with stub rules to get the build graph, then compiles with `zig c++`. No hand-kept file lists |
| Runner | `tests/elf-runtime/suite.py` stays the one entry point. Its backend launch code moves into `backends.py`, shared by its own cases and the external suites |
| Oracle | `linux-native`, same ELF, same uid, same environment. A case that does not pass natively is *invalid* in that run, not a failure of ours |
| Expectations | One line-oriented text file per suite and cell, statuses `pass`/`fail`/`skip`/`flaky`, a reason and an optional bug. An unexpected pass is an error, as in `smoke_expected_failures.txt` |
| CI | New check letter `U` in `runtime/tools/check_build.sh`: tree check plus a smoke subset on the x86-64 cells. The full matrix runs nightly through `tests/external/nightly.sh` and writes `summary.json` for a dashboard |

## 1. Vendoring

### Layout

```
tests/external/
  README.md                 this document
  import.py                 re-imports a component; --check verifies every upstream/ tree
  bridge.py                 the Bridge interface, Case, Invocation and CaseResult
  expectations.py           expectation files: parse, match, check, rewrite
  matrix.py                 cells, scheduling, differential verdicts, result and summary JSON
  nightly.sh                the full matrix, for CI
  ltp/
    UPSTREAM.txt                where upstream/ came from, and the exact rules that cut it
    upstream/               verbatim LTP subset, COPYING included
    bridge.py               the LTP bridge
    support/init.c          the init every case runs under (see "LTP bridge", Run)
    expectations/           one file per cell, e.g. x86_64-linux-worker-shadow.txt
    subsets/smoke.txt       the cases check U runs
  gvisor/
    UPSTREAM.txt
    upstream/               verbatim test/syscalls and test/util, LICENSE included
    bridge.py
    support/                build-system services the bridge provides (see "Adaptation")
    expectations/
    subsets/smoke.txt
  googletest/  UPSTREAM.txt  upstream/      libraries the gVisor bridge builds; reusable by any
  abseil-cpp/  UPSTREAM.txt  upstream/      later gtest-based suite, so they are components of their
  benchmark/   UPSTREAM.txt  upstream/      own rather than part of gvisor/
```

A *component* is a directory with `UPSTREAM.txt` and `upstream/`. A *suite* is a component with a
`bridge.py`. Libraries are components without a bridge.

### `UPSTREAM.txt`

Line-oriented, one key and value per line, `#` comments; `include` and `exclude` repeat. Patterns
are relative to the root of the upstream tree, `**` matches across directories, and a file is copied
when it matches an `include` and no `exclude`. `tree` is the SHA-256 of the sorted list of
`<sha256>  <path>` lines of every file in `upstream/`; `import.py` writes it, `import.py --check`
recomputes it. This is the LTP file as phase 2 will write it:

```
# Written by tests/external/import.py. Change the pins or the rules here and re-run it;
# never edit upstream/ by hand.
component  ltp
license    GPL-2.0-or-later  COPYING
source     https://github.com/linux-test-project/ltp/releases/download/20260930/ltp-full-20260930.tar.xz
sha256     b9837481134fa6eabce91c2fba57d96695f81360468f83e11e6982584ad4d29d
version    20260930
commit     2279d708c817db657611a30c427c7d06c4360049
imported   2026-12-03
include    COPYING
include    VERSION
include    Makefile
include    configure
include    compile
include    missing
include    config.guess
include    config.sub
include    install-sh
include    m4/Makefile.in
include    include/**
include    lib/**
include    libs/**
include    runtest/syscalls
include    testcases/kernel/include/**
include    testcases/kernel/syscalls/**
exclude    lib/newlib_tests/**
exclude    lib/tests/**
tree       <sha256, written by import.py>
```

The gVisor file pins a release tag (`release-YYYYMMDD.N`) and its commit, `source` being the
GitHub archive of that commit. googletest, abseil-cpp and benchmark are pinned to the versions
gVisor's own `MODULE.bazel` names at that commit (today: googletest 1.18.0, abseil-cpp 20260817.0,
google_benchmark 1.10.0). `import.py gvisor` reads `MODULE.bazel` and refuses to import when the
library components disagree with it, so the four components move together.

### `import.py`

```
python3 tests/external/import.py ltp [--version 20261231]   re-import, optionally at a new pin
python3 tests/external/import.py --check                     verify every component, no network
```

Re-import: download `source` into a fresh temporary directory, verify `sha256`, unpack, apply the
include/exclude rules, refuse to continue unless the license file named on the `license` line is
among the copied files, replace `upstream/` wholesale (so deleted upstream files disappear), rewrite
`imported` and `tree`, and print the file count and size. With `--version` it first resolves the new
`source`, `sha256` and `commit` (release tags for LTP and gVisor, tags for the libraries). The
import is reproducible: the same `UPSTREAM.txt` gives the same tree, byte for byte, on any machine.
Re-importing is its own commit, followed by a commit with the expectation changes the new version
causes (`suite.py --update-expectations`, section 5).

Network is needed only for re-import. Building and running never fetch anything.

**LTP comes from the release tarball, not git.** The release tarball carries the `configure`
script generated by autoconf, so building needs only `sh`, `make` and zig, not autoconf, automake
or pkg-config's m4 macros. It is still verbatim upstream: what LTP itself publishes. The trial below
used exactly the include list above.

### Adaptation: in the bridge, never as patches

Inside `upstream/` nothing is changed, and phase 2 adds no patch files either. Reasons:

- The upstream tests are the oracle. A patch to a test file changes what is being asserted, and the
  review of that change is invisible in the matrix. If a test is wrong for us, the expectation file
  says so, with a reason, in plain sight.
- Patches rot. Every re-import would mean rebasing them, and a patch that applies with fuzz can
  silently change meaning. Without patches, re-import is mechanical and `--check` is exact.
- What really needs adapting is never the tests. It is the build system around them, which the
  bridge replaces anyway: LTP's `configure` needs cross-compilation settings; gVisor's Bazel needs a
  substitute that can compile its targets with zig and provide the Bazel runfiles library. Those
  are bridge inputs, not edits.

So the bridge owns exactly three kinds of adaptation:

1. **Build configuration**: compiler, target, flags, `configure` arguments, include order.
2. **Build-system services** in `<suite>/support/`, for things the upstream build system itself
   provides and we do not run: for gVisor, the `tools/cpp/runfiles/runfiles.h` API that
   `test/util/test_util_runfiles.cc` includes (Bazel's runfiles library; our version maps a runfile
   path to `$RUNFILES_DIR/<path>`). Libraries that tests call (googletest, abseil, benchmark) are
   never substituted: they are vendored components, compiled unmodified.
3. **The case list and per-case metadata**, derived from upstream's own description
   (`runtest/syscalls`, gVisor's `BUILD` files), plus expectation entries.

A test file that does not compile with musl is not patched either. Its binary is missing, so it
cannot pass natively, so it is invalid in every cell (section 4) and shows up in the summary as a
build error.

The existing `tests/elf-runtime/gvisor/test/util/test_util.h` is a hand-written stand-in for
gVisor's `test/util`; phase 2 deletes it, because the real `test/util` compiles once abseil is
vendored.

### Licensing

| Component | License | File kept in `upstream/` |
| --- | --- | --- |
| LTP | GPL-2.0-or-later (some files GPL-2.0-only) | `COPYING` |
| gVisor | Apache-2.0 | `LICENSE` |
| googletest | BSD-3-Clause | `LICENSE` |
| abseil-cpp | Apache-2.0 | `LICENSE` |
| benchmark | Apache-2.0 | `LICENSE` |

What that means for this repository:

- The test programs are separate programs. They are built into a work directory, run as guest
  processes, and talk to the runtime only through the Linux system call interface and their exit
  status and output. Nothing from `tests/external/` is compiled into or linked with anything under
  `runtime/`. The vendored trees sit beside our code as an aggregate, each under its own license.
- The bridges, the runner and the expectation files are our own code and data. They invoke LTP's
  build and parse its output; they include no LTP code.
- **Never copy LTP code into `runtime/`**, not even a helper or a table "for reference": that would
  bring GPL code into the runtime. Reading LTP to understand Linux behaviour is fine; the runtime is
  written from the Linux man pages and the tests' observable results. gVisor's code is
  Apache-2.0, so borrowing from it is possible, but it needs attribution and the license notice
  next to the borrowed code; prefer not to.
- Built LTP binaries are GPL-2.0 works. We do not distribute them (they live in `work/` and CI
  artifacts). If they are ever published, publish them with the corresponding `upstream/` source.
- Every component keeps its license file, and `import.py` refuses a rule set that drops it.
  Apache-2.0 components that ship a `NOTICE` file keep it too (none of the current ones does).

### Size budget

Measured on 2026-12-03 from the pinned versions (gVisor at master `ad848d9` of that day; the
release tag phase 2 pins differs by days):

| Component | Version | Subset | Files | Size |
| --- | --- | --- | ---: | ---: |
| LTP | 20260930 release tarball | the `UPSTREAM.txt` rules above | 2,652 | 6.4 MiB |
| gVisor | master, 2026-12-03 | `test/syscalls/**`, `test/util/**`, `LICENSE`, `MODULE.bazel` | 423 | 6.0 MiB |
| abseil-cpp | 20260817.0 | `absl/**/*.{h,cc,inc}` minus `*_test*.cc`, `*_benchmark.cc`, `testdata/`; `LICENSE` | 576 | 5.8 MiB |
| googletest | 1.18.0 | `googletest/{include,src}/**`, `googlemock/{include,src}/**`, `LICENSE` | 60 | 1.6 MiB |
| benchmark | 1.10.0 | `include/**`, `src/**`, `LICENSE` | 55 | 0.3 MiB |
| **Total** | | | **3,766** | **20.1 MiB** |

Compressed, that is about 5.8 MiB as git loose objects and 4.1 MiB packed. The repository today is
399 tracked files and 5.2 MiB, so vendoring makes the checkout about four times larger in bytes;
clone size grows by roughly 4 MiB. The abseil subset is nearly all of `absl/`: the include closure of
gVisor's `test/util` and `test/syscalls/linux` reaches 39 of its directories (strings, time,
synchronization, flags, and through flags log, hash, crc, debugging and more), so a finer cut would
save under 0.5 MiB and would have to be recomputed on every re-import. Budget: **25 MiB** of vendored
source; a component that would push past it needs a narrower rule set or a decision here.

Build output is not small: LTP's 1,561 x86-64 binaries are about 0.4 GiB stripped (282 KiB each as
static PIEs) and 3.5 GiB with debug information, so the bridge links with `-s` and `-g0` and offers
`--debug` for local investigation. gVisor's ~270 test binaries each link abseil and googletest
statically; expect around 1 GiB per architecture.

## 2. Suites, in priority order

### 1. LTP syscalls

What: `testcases/kernel/syscalls` (385 directories, 1,423 C files), the cases named in
`runtest/syscalls` (1,552 entries, 1,542 distinct binaries), `lib/` (libltp) and the `libs/`
helpers the syscall tests link (`newipc`, `ipc`, `sigwait`, `numa`, `swap`, `vdso`).

Why first: it is the broadest syscall-level suite, every case is a standalone C program with a
machine-readable exit status, and it builds with musl (LTP's own CI builds on Alpine).

Trial on this host (x86-64 Linux, zig 0.15.2, the subset above): LTP's `configure` configured for
`x86_64-linux-musl` with `CC="zig cc -target x86_64-linux-musl"`; `libltp.a` built; building every
syscall directory produced 1,561 binaries in about 25 s on 4 cores with a warm zig cache. Two
directories did not build, `fmtmsg` (musl has no `addseverity`) and `timer_create` (two tests),
which are exactly the files LTP's own `ci/alpine.sh` removes. Sample native runs as an
unprivileged user: `getpid01`, `brk01` and `clone01` pass.

### 2. gVisor syscalls

What: gVisor's `test/syscalls/linux` (306 `.cc` files: 2,258 `TEST`, 1,125 `TEST_F` and 1,115
`TEST_P` macros, the last expanding to several cases each), its `test/util` support library, and
the 259 `syscall_test` entries of `test/syscalls/BUILD` that say which binaries are tests and how
large they are. Libraries: googletest/googlemock, abseil-cpp, Google Benchmark (three files call
`benchmark::DoNotOptimize`, and `test_util_impl.cc` initialises benchmark flags).

The external matrix uses the vendored sources and real gVisor `test/util`. The existing
`gvisor.common` case remains available for the platform lanes that use its focused probe.

Gaps phase 2 accepts: tests that gVisor itself marks `allow_native = False` are not cases. Tests that
need `CAP_SYS_ADMIN` or root skip themselves natively when unprivileged (`SKIP_IF`), so they are
invalid until the privileged lane exists (section 4).

### Later

- **Language runtimes.** CPython's `regrtest` subset (`python3 -m test <module>`), Node's own test
  subset. These run unmodified distribution packages inside a root file system; the bridge's
  "upstream" is the distribution package set, pinned by version and digest in its `UPSTREAM.txt`, and
  nothing is vendored (the rootfs is fetched once into a cache by digest).
- **Real applications** from Alpine and Debian root file systems: busybox, coreutils, git, python,
  node, gcc, sqlite, curl. These are declarative cases, not vendored code: one file per
  application in `tests/external/apps/cases/`, naming the rootfs (distribution, release,
  architecture, package list with versions), the command, its stdin, the expected exit status and
  output patterns. The `apps` bridge reads them; the same runner, expectations and matrix apply.
  The hand-written `rootfs.*`, `python.*`, `node.*` and `cli.*` cases in `suite.py` move here.

## 3. The bridge interface

Each suite's `bridge.py` defines one class implementing this interface (`tests/external/bridge.py`):

```python
@dataclass(frozen=True)
class Case:
    id: str                 # stable and unique in the suite: 'getpid01', 'pipe_test:PipeTest.Flags/3'
    family: str             # what the case exercises, for clustering: 'getpid', 'pipe'
    timeout: float          # seconds on linux-native; cells scale it
    exclusive: bool = False # must run with no other case in parallel


@dataclass(frozen=True)
class Invocation:
    argv: list[str]         # argv[0] is the ELF, as a guest path
    env: dict[str, str]     # the guest environment, complete; nothing is inherited


@dataclass(frozen=True)
class Completed:
    exit_status: int | None # None when killed by a signal or the timeout
    signal: int | None
    timed_out: bool
    stdout: bytes
    stderr: bytes
    duration: float


@dataclass(frozen=True)
class CaseResult:
    status: str             # one of STATUSES
    signature: str = ''     # first failure, normalised (no paths, pids, addresses, numbers)
    errnos: tuple = ()      # errno names in the failure messages, in order: ('EINVAL', 'ENOSYS')
    detail: dict = field(default_factory=dict)   # suite-native counts and messages
    call: str = ''          # the call that failed, constants kept: socket(1, 5, 0), getsockopt(_, 6, 9, _, _)


STATUSES = ('pass', 'fail', 'broken', 'unsupported', 'timeout', 'crash', 'build-error')


class Bridge(Protocol):
    name: str                       # 'ltp'
    components: tuple[str, ...]     # vendored components it builds from: ('ltp',)

    def build(self, arch: str, out: Path, zig: Path, cases: Collection[str] | None) -> None:
        """Build static PIE Linux ELFs for arch ('x86_64' or 'aarch64') into out, for the given
        case ids or all cases. Incremental, parallel, never fails as a whole because one test
        does not compile: such cases report build-error."""

    def cases(self, arch: str, out: Path) -> list[Case]:
        """The suite's cases for a build in out."""

    def invocation(self, case: Case, guest: GuestLayout) -> Invocation:
        """How to run one case. GuestLayout gives the guest paths of the build (read-only) and of
        the case's own scratch directory (writable, fresh, empty)."""

    def result(self, case: Case, completed: Completed) -> CaseResult:
        """Map the suite's own result to the common one."""
```

Common rules for every bridge:

- **Build**: `zig cc`/`zig c++ -target <arch>-linux-musl`, static PIE (`-fPIE -static -pie`),
  `-O2 -g0 -s`; for aarch64 also `-ffixed-x18` and `-Wl,-z,max-page-size=16384`, as the existing
  gVisor build does, so the same ELF runs on the macOS worker. The build directory records the
  component `tree` digests and the zig version; a mismatch rebuilds.
- **One case, one guest process tree.** A case never shares a process with another case. Results
  come from the exit status and the standard streams, never from files the guest writes: the
  file system is itself under test, and a broken write path must show up as a failed case, not as
  a runner error.
- Results are pure functions of `Completed`, so a stored run can be re-classified offline.

### LTP bridge

- **Build.** In `out/`: run `upstream/configure --host=<arch>-linux-musl` with
  `CC="zig cc -target <arch>-linux-musl"`, `AR`/`RANLIB` from zig, `PKG_CONFIG_LIBDIR` pointing at
  an empty directory (so the host's libraries are never found: no libaio, libnuma, libcap,
  libacl or libkeyutils, and the tests that need them compile their `TCONF` fallbacks),
  `CFLAGS=-O2 -g0 -fPIE` and `LDFLAGS=-static -pie -s`. Then `make` in `lib/`, the needed `libs/`,
  and each needed leaf directory of `testcases/kernel/syscalls`, out of tree
  (`make -C out/<dir> -f upstream/<dir>/Makefile top_srcdir=… top_builddir=…`). The bridge runs the
  leaf directories itself, in parallel and with `-k`, instead of LTP's top-level trunk Makefile,
  which walks directories serially and stops at the first failure. The Makefiles are LTP's own, so
  a re-import picks up upstream build changes with no bridge change.
- **Cases.** One per `runtest/syscalls` line: id is the tag (first field), argv the rest.
  `family` is the source directory of the binary. `timeout` comes from LTP's own per-test timeout
  (default 30 s, scaled per cell through `LTP_TIMEOUT_MUL`) plus a margin for setup; the runner's
  hard limit only catches a hung LTP watchdog.
- **Run.** Environment: `TMPDIR=<scratch>`, `LTP_TIMEOUT_MUL=<cell multiplier>`,
  `PATH=<build bin dirs>` (tests such as `execve01` run their `_child` helpers through `PATH`),
  `LTPROOT=<build>`, `LTP_COLORIZE_OUTPUT=0`.
  Every case runs under `support/init.c`, a fork-and-wait init: a guest's first process is pid 1,
  and LTP's library takes `getppid() == 1` in a test's main process for its own process having
  exited. The init runs on every cell, native included (there as a subreaper), so the oracle runs
  what the cells run; a case killed by a signal the init (as pid 1) cannot raise on itself exits
  128 + the signal, which the result reads as `crash`.
- **Result.** LTP's exit status is the OR of its result flags (`TFAIL` 1, `TBROK` 2, `TWARN` 4,
  `TCONF` 32; `TCONF` is dropped when anything passed), for new-API and legacy tests alike. Bit
  `TBROK` → `broken`; else `TFAIL` → `fail`; else `TCONF` alone → `unsupported`; else 0 → `pass`
  (`TWARN` is kept in `detail.warnings`). A signal death or a missing `Summary:` block from a
  new-API test → `crash`; the timeout → `timeout`. `signature` is the first `TFAIL` or `TBROK`
  line with the file prefix and numbers removed; `errnos` are the `E…` names in it
  (`expected EINVAL, got ENOSYS` → `('EINVAL', 'ENOSYS')`).

### gVisor bridge

- **Build graph.** Evaluate `test/syscalls/BUILD`, `test/syscalls/linux/BUILD`,
  `test/syscalls/linux/rseq/BUILD` and `test/util/BUILD` as Python with stub definitions for the
  Starlark rules (`cc_binary`, `cc_library`, `cc_test`, `syscall_test`, `select`, `select_arch`,
  `select_system`, `glob`; names a `load()` brings in default to inert values). That yields every
  target's `srcs`, `hdrs`, `deps`, `defines` and `linkopts`, and each `syscall_test`'s `size`,
  `shard_count`, `allow_native` and `args`. Tried on today's master: the four files evaluate with
  ~20 lines of stubs, giving 273 binaries, 65 libraries and 259 syscall tests. Dependencies on
  `@com_google_absl//absl/...`, `@com_google_googletest//...` and `@com_google_benchmark//...` map
  to the vendored components. This keeps the bridge free of hand-kept file lists: upstream's BUILD
  is the manifest.
- **Build.** Compile abseil, googletest/googlemock and benchmark once per architecture into static
  libraries (their sources are the non-test files of each component), compile `test/util` and the
  helper libraries, then link one ELF per test target and per helper binary (`exec` workloads and
  the like, which tests reach through `RunfilePath`). Include path: `gvisor/upstream`,
  `gvisor/support`, the library components.
- **Cases.** Run each test binary once with `--gtest_list_tests` on the reference backend of its
  architecture (cached in the build directory). One case per gtest case: id
  `<binary>:<Suite.Name>` (parameterised names keep their `/N`). `family` is the binary name
  without `_test`. `timeout` from the `syscall_test` `size`: small 60 s, medium 300 s, large 900 s,
  Bazel's defaults.
- **Run.** `argv = [binary, '--gtest_filter=<Suite.Name>', '--gtest_color=no']`, environment
  `TEST_TMPDIR=<scratch>`, `RUNFILES_DIR=TEST_SRCDIR=<build>`, `HOME=<scratch>`. Leaving
  `TEST_ON_GVISOR` unset makes the tests assert Linux's behaviour.
- **Result.** From googletest's standard output markers: `[       OK ] <name>` → `pass`,
  `[  SKIPPED ] <name>` → `unsupported`, `[  FAILED  ] <name>` → `fail`; no marker with a signal or
  an unexpected exit → `crash`; the timeout → `timeout`. `signature` is the first failure message
  (`Value of: …  Expected: …  Actual: …`) with the source location stripped; `errnos` from
  `SyscallFailsWithErrno(E…)` and `with errno E…`. gtest's XML and JSON reports are files the guest
  writes; the bridge does not depend on them (common rules above).

## 4. The runner

### One runner: `suite.py`

`tests/elf-runtime/suite.py` already runs ELFs on `linux-native`, `macos-runtime` and
`windows-runtime` and writes JSON. It gains the external suites rather than a second runner growing
beside it:

- **`tests/elf-runtime/backends.py`** (new, extracted from `suite.py`): how to launch a guest ELF on
  each backend: the native process, `vmia` on macOS and Windows, CrossOver, and two
  backends `suite.py` lacks today: `linux-worker` (the Linux `vmia run --cpu`, as
  `tests/linux/run.sh` uses it) and `windows-wine` (the engine-test build of
  `tools/build_windows.sh` under wine, with `--engine`, as `runtime/tools/wine_smoke.sh` uses it). Both the
  existing hand-written cases and the external suites launch through it, so there is one place
  that knows how to run a guest on each host.
- **`tests/external/matrix.py`**: cells, scheduling, differential verdicts, expectation checks and
  the JSON output. `suite.py` calls it when `--suite` is given.

```
python3 tests/elf-runtime/suite.py --suite ltp \
    --cell x86_64-linux-native --cell x86_64-linux-worker-shadow --cell x86_64-windows-wine-shadow \
    --work work/external [--subset smoke] [--case 'mmap*'] [--jobs 4] \
    [--update-expectations] [--oracle results/ltp/x86_64-linux-native.json]
```

Exit status as today: 0 all as expected, 1 a regression or unexpected pass, 2 setup error.

### Matrix dimensions and cell ids

A cell is `<arch>-<backend>[-<engine>][@<cpu>][+<identity>]`; `@host` is the default and is
omitted, and so is the unprivileged identity ("Identities" below).

| Backend | Arch | Engines | CPU baselines | Status |
| --- | --- | --- | --- | --- |
| `linux-native` | x86_64, aarch64 | (none) | the host's | the oracle |
| `linux-worker` | x86_64 | `shadow` | `host`, `x86-64-v1`…`v4` (`--cpu`) | phase 2 |
| `windows-wine` | x86_64 | `shadow` (`--engine`) | `host`, `x86-64-v1`…`v4` (`--cpu=`) | phase 2 |
| `windows-runtime` | x86_64 | as wine | as wine | on a Windows host, later |
| `macos-runtime` | aarch64 | the macOS worker's | the host's | later; needs an aarch64 Linux oracle |

The runner asks each backend which engines and baselines it has, and refuses cells it cannot run.
shadow is the one engine since the AOT engine was retired (its cells, `-aot`, went with it); the
cell id keeps the engine so that another can join. Phase 2's baseline: `x86_64-linux-native`,
`x86_64-linux-worker-shadow`, `x86_64-windows-wine-shadow`. Nightly adds
`x86_64-linux-worker-shadow@x86-64-v2`: syscall suites barely depend on the CPU baseline, so one
cell is enough to catch translator differences there.

### Guest layout contract

Each run has a root directory `R` holding `R/build` (the bridge's build, read-only to the guest)
and `R/cases/<n>/` (one fresh, empty scratch directory per case, removed after a pass). A backend
maps `R` to a guest path: itself on `linux-native` and `linux-worker`, `/vmia-test` through the
launcher's single `--mount` on `windows-wine`. The bridge sees only guest paths
(`GuestLayout`), so it never knows which backend runs it. The scratch directory replaces `/tmp`
for the suite (`TMPDIR`, `TEST_TMPDIR`): the Windows worker's `/tmp` is private to each process,
and LTP's checkpoints and gVisor's multi-process tests need a directory every process of the case
shares.

### Differential mode

The `linux-native` cell runs first, on the same ELFs, with the same environment and uid. Per case:

- native `pass` → the case is **valid**; every other cell must pass it, or list it in its
  expectations;
- native anything else (`unsupported` because it needs root or a device, `fail` because of the
  host kernel's own behaviour, `build-error`) → the case is **invalid** in this run and is not
  counted against any cell. Its native status is recorded, so the summary shows how much coverage
  is lost and why.

Native results are cached under the work directory, keyed by the build's digest and the host
kernel release, so a second run against the same build skips the oracle. `--oracle FILE` takes the
native results from a JSON file instead, which is how a macOS or Windows host gets an oracle from
a Linux machine of the same architecture.

### Identities

A cell's guest runs as one of two identities, and the native run it is compared with runs as the
same one (`backends.py`, `IDENTITIES`):

- **unprivileged** (no suffix): when the runner is root, the native cases run as uid/gid 65534 with
  no supplementary groups (root on the host kernel would let LTP's `swapon`, `settimeofday`,
  `mount` or `reboot` tests change the machine), and the worker's guest runs as the same uid and gid
  (`vmia run --user 65534:65534`); otherwise both run as the invoking user. Before 2026-12-19 the
  worker's guest was root here (no `--user`) while the native cases ran as nobody: a case that a
  guest user other than root breaks passed under the worker, and the comparison did not see it.
- **`+root`**: the guest is root with set-user-ID programs honoured (`vmia run --user 0
  --allow-setuid`), the worker itself still runs as the unprivileged user on the host, so the guest's
  root is the kernel's model only, never the host's. The native cell `x86_64-linux-native+root`
  runs as real root on the host, which only a root runner can do, and only for gVisor (whose root
  cases make files, namespaces and credentials of their own, and change no machine state LTP's do).
  On any other runner the native results come from the committed oracle `gvisor/oracle/x86_64+root.txt`,
  written by a full native run as root with `--update-expectations`.

Whatever the identity, a case may drop to another user (gVisor's root cases do: `chown_test` to
65534, `link_test` to its scratch uid, `proc_test`'s fdinfo children to 1000), so the run root is
world-searchable on purpose, whatever the runner's umask (`matrix.py`, `Stage`, `open_to_all`):
its directories are 0755 (the build, `cases/`, `cases/<cell>/` and each case's directory) and its
files readable by all. Before 2026-12-20 only the root itself was: a runner whose service sets
`UMask=0077` (`.github/runner/service.conf`) made `cases/` and the rest 0700, and a case that had
dropped its capabilities failed the path lookup with `EACCES` natively and under the worker alike,
where the oracle, recorded under umask 022, expects `EPERM` or success. Every case also
starts with umask 022 (`backends.py`, `execute`), natively and under the worker: under the
runner's 0077 a native `ChownFileSucceedsAsRoot` made its file 0600 and could not read it back as
the scratch user, while the worker's guest could, since vmia gives its first guest process 022
whatever its caller's umask. That is a difference from native Linux, where a child inherits its
caller's umask (`runtime/refactor/31-cli.md`, "guest 的环境变量"); forcing 022 on both sides
keeps the oracle independent of the runner and so does not test it.
`tests/external/test_stage.py` (check A) builds a stage and runs a launch under umask 0077 and
checks the modes and the launch's umask.

The wine cell runs as the invoking user, since the guest's identity there is the worker's own, and
takes no identity suffix. Each identity has its own native cache (`native/<suite>-<arch>+root.jsonl`)
and its own expectation file (`expectations/<cell>.txt`, the cell id with its suffix).

### Timeouts and parallelism

- Per case, the hard timeout is the case's `timeout` × the cell's multiplier (1 for native and
  `linux-worker`, initially 4 for wine, set in `backends.py`), plus 30 s. The same multiplier goes to the
  suite (`LTP_TIMEOUT_MUL`) so the suite's own watchdog fires first and reports properly. A timed
  out case is killed with its whole process group (the wine cell: with the wine process tree).
- Cases run in parallel, `--jobs` defaulting to the CPU count, each in its own scratch directory.
  `exclusive` cases run alone after the others. Cells run one after another.
- `--repeat N` reruns and records each attempt; `flaky` entries (section 5) are judged on all.
- A `regression` runs again alone, up to twice: one that then passes is `flaky-unregistered` (an
  error, labelled as a flake) or, when `tests/flaky/known.txt` registers it for the cell with a
  signature its failed logs match, `flaky-registered` (not an error, reported). The failed
  attempts' logs are kept as `NAME.attemptN.txt`; `runtime/refactor/50-flaky.md`.

### Result JSON

One file per suite and cell, `work/external/results/<suite>/<cell>.json`:

```json
{
  "format": "vmia-compat-results/1",
  "suite": "ltp",
  "components": {"ltp": {"version": "20260930", "commit": "2279d708c817db657611a30c427c7d06c4360049",
                         "tree": "…"}},
  "cell": {"id": "x86_64-linux-worker-shadow", "arch": "x86_64", "backend": "linux-worker",
           "engine": "shadow", "cpu": "host", "timeout_multiplier": 1},
  "runtime": {"commit": "…", "dirty": false, "worker_sha256": "…"},
  "host": {"system": "Linux 6.18.44 x86_64", "page_size": 4096, "cpus": 4},
  "started": "2026-12-03T10:00:00Z",
  "duration": 812.4,
  "cases": [
    {"id": "getpid01", "family": "getpid", "status": "pass", "native": "pass",
     "verdict": "pass", "duration": 0.31},
    {"id": "fcntl14", "family": "fcntl", "status": "fail", "native": "pass",
     "verdict": "expected-fail", "expectation": "fail", "duration": 1.02,
     "exit_status": 1, "signal": null,
     "signature": "fcntl(F_SETLK) with negative l_len: expected EINVAL, got 0",
     "errnos": ["EINVAL"], "detail": {"passed": 12, "failed": 1, "broken": 0, "warnings": 0},
     "log": "logs/x86_64-linux-worker-shadow/fcntl14.txt"},
    {"id": "swapon01", "family": "swapon", "status": "unsupported", "native": "unsupported",
     "verdict": "invalid", "duration": 0.08}
  ],
  "summary": {"cases": 1552, "valid": 0, "invalid": 0, "pass": 0, "expected-fail": 0,
              "flaky": 0, "skipped": 0, "regression": 0, "unexpected-pass": 0, "stale-expectation": 0}
}
```

`verdict` is one of `pass`, `expected-fail`, `flaky`, `skipped`, `invalid`, `regression` (a valid
case that does not pass and is not listed), `unexpected-pass` (listed `fail` but passed),
`flaky-unregistered` and `flaky-registered` (a regression that passed when run again alone, above).
`regression`, `unexpected-pass` and `flaky-unregistered` make the run fail. Logs (both streams, first 64 KiB of each) are kept for every case that is not
a `pass`.

## 5. Expectations

One file per suite and cell: `tests/external/<suite>/expectations/<cell>.txt`. A cell with no file
is not allowed to run (`--update-expectations` creates it). The default for every valid case is
`pass`; files list only the exceptions, which keeps them short and makes every new upstream case a
real test.

Format, one entry per line (the entries are illustrative):

```
# x86_64-linux-worker-shadow@x86-64-v2.txt
include  x86_64-linux-worker-shadow.txt

# status  case pattern              bug         -- reason
fail      fcntl14                   #41         -- F_SETLK with a negative l_len is accepted, not EINVAL
fail      fcntl14_64                #41         -- same
fail      pipe_test:Pipe*/PipeTest.OffsetCalls/*  -- pread on a pipe returns EINVAL, not ESPIPE
skip      futex_cmp_requeue0[12]                -- hangs the worker; fix before enabling (#57)
flaky     clock_nanosleep0[12]      #63         -- 10 ms tolerance missed when the host is loaded
pass      mmap04                                -- fails only with the host's CPU features, which the included file lists
```

- Fields are separated by whitespace. `status` is `pass`, `fail`, `skip` or `flaky`. `case pattern`
  is a case id or an `fnmatch` pattern (`*`, `?`, `[…]`) over case ids. The optional `bug` is a
  token starting with `#` (an issue number) or `https://`. Everything after ` -- ` is the reason,
  which is required for every status but `pass`.
- `include FILE` (a sibling file) inserts that file's entries at that point. **The last matching
  entry wins**, so a cell file states what differs from the file it includes; the example's last
  line overrides an inherited `fail`.
- `fail`: the case must not pass. Any non-pass status (`fail`, `broken`, `crash`, `timeout`,
  `unsupported`) satisfies it; the result JSON keeps the actual status, and the summary reports
  changes of failure kind as information, not as errors. **A pass is an error** (`unexpected-pass`):
  take the entry off in the commit that makes it pass, as with `smoke_expected_failures.txt` and
  Wine's `todo_wine`.
- `skip`: the runner does not run the case. Only for cases that endanger the run itself (hang the
  worker beyond the timeout's reach, exhaust the host); the reason says what.
- `flaky`: run and recorded, neither outcome is an error. A `flaky` entry should carry a bug.
- An entry that matches no case at all is an error (`stale-expectation`): it catches renames on
  re-import. An entry that matches only invalid cases is a warning.

`--update-expectations` rewrites the cell's file from a run: it removes entries whose cases now
pass, adds a `fail` line for each regression with the reason `baseline YYYY-MM-DD: <signature>`,
and keeps existing reasons, bugs and comments for entries that still apply. This produces phase
2's first baseline, and later the follow-up commit of a re-import. A human then replaces the
generated reasons with real ones as failures get understood.

## 6. CI

### Check letter `U` (check_build)

`runtime/tools/check_build.sh` gets:

```
# U  External conformance suites (tests/external): the vendored trees match their UPSTREAM.txt
#    digests, and the smoke subsets of LTP and gVisor, built with zig, run on x86-64
#    linux-native, the Linux worker and, where wine is present, the Windows x64
#    worker under wine, against the expectation files. Needs an x86-64 Linux host; skipped on
#    other machines. Builds the smoke subsets for aarch64 as well. gVisor's guard subset
#    (about 1200 cases across the syscall families) runs on linux-native and the Linux worker
#    only, and its root guard (about 340) on the same two as root ("Identities").
```

The smoke subsets (`<suite>/subsets/smoke.txt`, the same pattern syntax as expectations, one per
line) are chosen so `U` takes a few minutes with a warm zig cache: about 100 LTP cases covering
each syscall family once, and the gVisor binaries that `common.json` lists today plus a few more.
`U` builds only what its subset needs. Expectations are enforced exactly as in the full run, so a
fix that makes a smoke case pass must update the expectation file in the same commit. Without
wine, the wine cell is reported as skipped, like `S` and `N`.

### The guard subset

`gvisor/subsets/guard.txt` guards Linux's syscall semantics against regressions on every push to
the main branch; it does not measure coverage. It lists 1176 gVisor cases, by case id, that pass
natively and under the Linux worker, a few from each family:

| Family | Cases | Binaries |
| --- | --- | --- |
| files and directories | 258 | access, chdir, fchdir, creat, mkdir, fsync, read, readv, preadv, preadv2, pwritev2, fadvise64, copy_file_range, sendfile, partial bad buffers, lseek, open, open_create, openat2, stat, statfs, unlink, link, rename and renameat2, truncate, fallocate, mknod, utimes, getdents, operations on an unlinked file |
| descriptors | 176 | dup, fcntl (flags, owner and signal, POSIX and OFD locks), ioctl (FIONBIO, FIOCLEX, FIOASYNC), pipe, FIFOs, splice and tee, readahead, select, poll, ppoll and pselect's argument checks, epoll, eventfd, timerfd, inotify |
| memory | 193 | mmap (of a file, a pipe, `/dev/zero`, past a file's end) and mprotect, munmap, mincore, mremap (of a locked mapping too), madvise, msync, mlock, mlockall and `RLIMIT_MEMLOCK`, process_vm_readv and process_vm_writev |
| processes | 189 | fork and clone3, exit, wait4 and waitid, prctl, execve's failures, uname, arch_prctl, personality, getpriority and setpriority, ioprio, sched_setattr and sched_getattr, CPU affinity, `/proc/self` and `/proc/PID` (thread-self, mem, fd, fdinfo, task, status, another process's environ, cwd and root, auxv, ns), `/proc/sys` and `max_user_namespaces`, `execve` of hand-written ELF files |
| signals | 44 | sigaction, sigprocmask, kill, tgkill, tkill, rt_sigqueueinfo, sigtimedwait, CPU exceptions, FP state across fork and in nested handlers, iret to a bad handler |
| clocks | 7 | clock_gettime, clock_nanosleep's argument checks, time's bad address |
| sockets | 187 | AF_UNIX stream, datagram and seqpacket (socketpair, unbound, filesystem and abstract names, listener close, blocking sendmsg, readv, boolean and forced-buffer `SOL_SOCKET` options), bind and accept, signal-driven I/O, TCP and UDP on loopback, netlink route and `SIOCGIF*` |
| credentials and ownership | 33 | uidgid, prctl's keep-caps, chmod, chown, `/proc/PID/uid_map` and `gid_map`, rlimits, oom_score |
| futex and System V IPC | 40 | futex (wait, wake, wake-op, PI, robust lists), shm, semaphores |
| terminals | 49 | pseudo-terminals: open, termios and termios2, input and output flags, canonical mode, window size, controlling terminal, sessions and foreground process group |

It runs after the gVisor smoke subset, in the same work directory, on `x86_64-linux-native` and
`x86_64-linux-worker-shadow` only, with its results in `OUT/U/results-guard`; `U` prints its two
summary lines prefixed with `gvisor guard:`. It is a second subset rather than a larger
`smoke.txt` because the smoke subset also runs in the wine cell and is built for aarch64, and the
guard was chosen from the Linux worker's results alone: in the wine cell it would be a different
set, and the aarch64 build would only cost time. A guard case that stops passing is a regression
to fix, not an expectation to add.

How it was chosen (2026-12-14, commit `613f00cd`): the full gVisor run of the two cells on the CI's
Linux runner (AMD EPYC 9754, 32 CPUs, Ubuntu 24.04, Linux 6.8) in the CI's sandbox, as its
unprivileged user; from the cases that passed in both and that the expectation file does not
list, a few per family, leaving out those that sleep or measure time (timerfd's periodic and
blocking reads, clock_nanosleep's sleeps, `ppoll` and `pselect` timeouts, itimers, `vfork_test`)
and those that cost seconds (most of `futex_test`'s concurrency cases). Case ids rather than
`binary:*`, so a re-import adds no case unseen and cases that need root are not run. Then `U` ran
five times there with the subset, and the subset alone three times at once with `--repeat 5`
(fifteen runs of every case under load): no case failed or differed in either cell, so none was
dropped. Families it does not have: `flock` and `signalfd` (their test binaries do not build
against musl), rlimits beyond two unprivileged cases (`rlimits_test`'s others need `CAP_SYS_RESOURCE`), `wait` (a batch of `wait_test`
hangs under the worker), POSIX timers (the expectation file lists all of `timers_test` as
failing, though some cases pass now) and itimers (most of `itimer_test` fails). What that run
found about `wait_test`, `timers_test` and the expectation file is in `runtime/refactor/TODO.md`.

Grown by 73 cases on 2026-12-14 (commit `84320e23`), where the first set was thinnest: terminals
(none before), `ioctl` on descriptors, credentials and ownership
(`chmod`, `chown`), processes, System V IPC, AF_UNIX seqpacket and abstract and filesystem names,
and the files the first set did not touch (`rename`, `truncate`, `fallocate`, `mknod`, vectored and
positional I/O). Chosen the same way, from a run of 78 binaries in both cells on the same runner in
the CI's sandbox; left out: cases that wait on a short timeout or sleep (pty's
`SwitchCanonToNoncanon`, `TermiosICANONEOF` and `TermiosONOCR`, semaphore's `SemCtlIpcStat` and
blocking `semop`s, `stat_times_test`, `getrusage_test`, `clock_gettime_test`'s and
`vdso_clock_gettime_test`'s monotonicity loops, `getcpu_test`), cases that read state shared by
every process on the host (`SemInfo`, `IpcInfo`, `ShmInfo`, `SIOCGIFCONF`), `SpliceTest` (seconds
under the worker) and the smoke subset's binaries. Then five runs of `U` there with the grown
subset, and the added cases alone three times at once with `--repeat 5`: none failed or differed
in either cell, so none was dropped. Clocks stay thin: what else passes in both cells measures
time.

Cost, measured there with a warm zig cache: the guard's run takes about 13 s of the worker
cell and adds about 2 s to `U`'s wall time, since it runs while LTP builds for aarch64. `U`
before and after, interleaved: 61 and 63 s, 60 and 62 s, 79 and 78 s (the machine is shared). The
first run after the change compiles the guard's binaries once (about 45 s; `U` took 168 s). The
73 added cases cost nothing measurable: `U` with the 355 and the 428 cases, interleaved, 78 and
79 s, 79 and 78 s, 78 and 79 s, 78 and 79 s, 80 and 79 s; the guard's worker cell 12.6 and 12.8 s.
The 25 binaries it adds are compiled once, which the zig cache made quick there.

Grown by 46 cases on 2026-12-15 (on `d59a87ed`), from binaries the set did not have: `wait4` and
`waitid` (9 of `wait_test`, none before), `/proc/self` and `/proc/PID` (7 of `proc_test`),
operations on an unlinked file (`deleted_test`), `fchdir`, FIFOs, `ppoll`'s and `pselect`'s argument
checks, `readv` on sockets, AF_UNIX's `socket_unix_stream_test`, `socket_unix_dgram_local_test`,
`socket_unix_seqpacket_local_test` and a blocking `sendmsg`, a locked `mremap`, nested signal
handlers' FP state, and a `CLOCK_BOOTTIME` timerfd. Chosen the same way, but not on the CI's runner:
on a 4-CPU development machine (Intel Xeon at 2.1 GHz, Ubuntu 24.04, Linux 6.18) as root, which runs
the cases as uid 65534; from runs of 63 binaries in both cells, cases that passed in both and that
the expectation file does not list. The `wait_test` cases are the ones whose children exit at once
(`Fork`, `NormalExit`, `MultipleForkOutOfOrder`, `SiblingChildren`, `WNOHANG`, bad options,
`SignalExit`, `WNOWAIT`): all 25 of them passed, so the batch that hangs is elsewhere in the binary
(most of its other cases sleep 3 to 10 s). Left out: cases that sleep, spin or wait on a timer
(`alarm_test`, `itimer_test`, `pause_test`, `concurrency_test`, `getrusage_test`,
`vdso_clock_gettime_test`, `clock_gettime_test`'s `CputimeId`, `preadv_test`'s stress, `ppoll`'s and
`pselect`'s timeouts and signal masks, the blocking socket tests' `RecvLessThanBufferWaitAll`,
`SendTimeout` and `RecvBlocks`, `wait_test`'s sleeping children), `proc_test`'s files that read the
host's state (`/proc/stat`, `/proc/loadavg`, `/proc/meminfo`, `/proc/cpuinfo`, mounts) and
`PidReuse`, `timerfd_test`'s `IllegalSeek` (skipped natively), and cases that pass under the worker
but that the expectation file still lists as failing (all of `close_range_test` but
`ConcurrentCalls`, half of `copy_file_range_test`, most of `mlock_test` and `sendfile_test`, and,
from the CI's full run, some of `timers_test`): they need the expectation file regenerated first.
`FifoTest.HangupDependsOnWhenReaderOpened` fails under the worker every time and is not listed
(`runtime/refactor/TODO.md`).
`rlimits_test` gives nothing as an unprivileged user: its four other cases need `CAP_SYS_RESOURCE`
or `CAP_SETUID`, and its three that run fail under the worker (listed). `symlink_test`,
`write_test`, `pread64_test`, `pwrite64_test`, `sysinfo_test`, `msgqueue_test`, `xattr_test`,
`processes_test`, `pidfd_test` and `fpsig_mut_test` do not build against musl. Clocks stay as thin
as they were. Then the 46 cases alone three times at once with `--repeat 5` (the native cell comes
from the oracle's cache, so the fifteen runs are the worker's), and `U` five times with the 474
cases: none failed or differed in either cell, so none was dropped. Locally 9 of the guard's earlier
cases are invalid (the TCP loopback pairs and `udp_bind_test`: they fail natively in that machine's
sandbox), so the 474 ran as 465 there; the CI's runner still decides before the merge.

Cost, measured there with a warm zig cache: `U` with the 428 and the 474 cases, interleaved, 55 and
55 s, 55 and 56 s, 54 and 55 s; the guard's worker cell 47.9 and 48.5 s, 47.8 and 48.6 s, 47.8 and
48.6 s (it is longer there than on the CI's runner because `U` gives the guard a quarter of the
CPUs: one job on 4 CPUs). The 14 binaries it adds were already compiled by the selection's runs; the
first `U` after the change took 297 s, with LTP's smoke subset built from nothing.

Grown by 154 cases on 2026-12-19, by making the kernel answer what these binaries ask rather than by
choosing among what already passed: `openat2_test` (38, all but the `*Race*` cases, which take
minutes under the worker), `splice_test` (18), `mmap_test` (27: `/dev/zero`, a pipe, the access
mode's `EACCES`, `SIGBUS` and `EFAULT` past a file's end, `MAP_32BIT`), `socket_domain_test`,
`socket_abstract_test` and `socket_filesystem_test` (9 each: the boolean `SOL_SOCKET` options and
`SO_RCVBUFFORCE`, for stream, datagram and seqpacket), `personality_test` (9), `affinity_test` (9),
`sched_test` (6), `priority_test` (6), `readahead_test` (6) and `wait_test` (8 more whose children
exit at once). The expectation file listed 126 of them as failing, most with `ENOSYS`; the other
28 (`mmap_test`'s cases at a file's end and on a pipe, two of `splice_test`'s errors and the eight
of `wait_test`) it did not list. From full runs of these binaries and of `sendfile_test` and
`pipe_test` (whose copies now share `splice`'s code) under the changed worker, the 385 lines of
the expectation file whose cases now pass are removed: 207 of cases that failed there before the
change, and 178 (AF_UNIX option cases for the other socket kinds, `sendfile_test`, `pipe_test`)
that the run of 2026-12-14 had already found passing (`runtime/refactor/TODO.md`). Chosen on the 4-CPU development machine of the
previous growth (as root, cases as uid 65534): the candidates once natively and three times under
the worker, every one passed every time. Left out: `SpliceTest.FromPipeMaxFileSize` (no
`RLIMIT_FSIZE`), `mmap_test`'s `AccessCOWInvalidatesCachedSegments`, `ExceedLimitAS` and
`PrivateAndShared`, and `wait_test`'s cases that sleep or clone with `CLONE_VM` but not
`CLONE_THREAD` (`EINVAL` under the worker). Not run on the CI's runner before the commit.

Grown again by 222 cases on 2026-12-19, the same way: `mlock_test` (18: `RLIMIT_MEMLOCK` for
`mlock`, `mlockall`, `MAP_LOCKED` and a growing `mremap`), `pty_test` (16: `TCGETS2` and the
`TCSETS*2` requests), `proc_pid_uid_gid_map_test` (14: a map written without its NUL),
`socket_unix_pair_test`, `socket_unix_unbound_stream_test` and `ioctl_test` (`FIOSETOWN`,
`SIOCSPGRP` and `SIGIO` on AF_UNIX sockets), `epoll_test` (10), `stat_test` (7: `statx`'s
`STATX_MNT_ID` and `STATX_ATTR_MOUNT_ROOT`), `lseek_test` and `getdents_test` (`SEEK_END` on
`/proc`), `truncate_test` (the set-user-ID bit dropped), `open_test`, `rename_test` and
`unlink_test` (`ENOENT` through a missing directory followed by `..`), `sendfile_test` (to a
file's end), and a few each of socket, netlink, IPC and `/proc` cases that already passed but
were listed as failing. The 341 lines of the expectation file whose cases pass natively and under
the changed worker are removed; 67 others that pass in a full run stay, as they measure time,
take minutes or fail natively. The whole-binary lines of `copy_file_range_test`, `fadvise64_test` and
`process_vm_read_write_test` give way to one line for each case that still fails under the worker. Chosen as the previous growth was: once natively and three times
under the worker, every one passed every time. Left out: `socket_unix_*`'s `FragmentedSendMsg`
and `FragmentedRecvMsg` (they pass natively only for this host's large `wmem_max`), pty's
master-side flip buffer cases, `inotify_test` (inotify is a stub), `mremap`'s copy of a shared
mapping (`old_size` 0), `statx` of a descriptor with `AT_EMPTY_PATH`, `proc_net_test` and
`mq_test`. Not run on the CI's runner before the commit.

Grown a third time by 326 cases on 2026-12-19, the same way: `proc_test` (71: another process's
`environ`, `maps`, `auxv`, `cwd` and `root`, rendered by that process and fetched through its relay;
`/proc/cmdline`, `/proc/devices`, `/proc/sys/kernel/random/uuid`, `cap_last_cap`, the overflow ids,
`randomize_va_space`, three of `/proc/sys/vm`, and `/proc/sys/user/max_user_namespaces` with its
per-namespace charge; the initial namespaces' links in `/proc/PID/ns`; the task directory),
`msync_test` (40: a `PROT_NONE` mapping is mapped), `exec_binary_test` (21: ELF headers without
`e_ehsize` or `e_version`, program headers outside the loaded segments), and a few each of
`fcntl_test`, `mmap_test`, `mremap_test`, `process_vm_read_write_test`, `open_test`, `readv_test`,
`stat_test`, `pty_test`, `posix_acl_test`, netlink route and AF_UNIX datagram and seqpacket cases
that the earlier fixes had made pass. The six lines of the expectation file whose cases now pass
are removed. Chosen as before (once natively and three times under the worker, all passed every
time); left out: `proc_test`'s files that read the host's state (`/proc/stat`, `loadavg`,
`meminfo`, `cpuinfo`, mounts), cases whose names say they sleep, wait, race or use threads or
signals, and `exec_binary_test`'s loader corners and `proc_test`'s cases that still fail
(`runtime/refactor/04-kernel.md`, "msync 和 ELF 头"). Not run on the CI's runner before the commit.

### The root guard

`gvisor/subsets/guard-root.txt` (390 cases) runs the guest as root: `x86_64-linux-native+root`
against `x86_64-linux-worker-shadow+root` ("Identities"). The guard above cannot see what needs
root or another user: as nobody those cases skip themselves natively, and before the identities
were made the same on both sides the worker's guest was root while the native cases ran as nobody.
Its cases, chosen on 2026-12-19, are of two kinds. 95 pass natively only as root:
`uidgid_test`'s `UidGidRootTest` (the set*id family, `setfsuid` and its capabilities, the
parent-death signal a change of identity clears), `capabilities_test`'s ambient set,
`chown_test` (as root, and refused to another user, pipes included), `chroot_test`,
`priority_test` (another uid needs `CAP_SYS_NICE`), `sticky_test`, `kill_test`,
`proc_pid_uid_gid_map_test`'s privileged maps, `proc_test`'s `fdinfo` and `mem` of another user's
process, System V IPC ownership, `SO_MARK`. The other 240 are the same
binaries' cases that pass as nobody too and run here as root (`access`, `chmod`, `chown`, `link`,
`unlink`, `utimes`, `open_create`, `truncate`, `mknod`, `semaphore`, `shm`): root's path through the
permission checks is the capability override, which the unprivileged guard never takes. Chosen as
the guard was, from a sweep of these binaries as root: once natively, three times under the worker,
every one passed every time; left out are names that say they race, sleep, wait or use threads,
and `AmbientCapabilitiesTest.ClearedOnFilePriv`, which reads a child's `/proc/PID/status` once the
child's name changes, a moment Linux's `execve` also reaches before it commits the new credentials
(`begin_new_exec`), and failed once in a loaded run.

Since then it has also `posix_acl_test`'s tmpfs cases (POSIX ACLs, runtime/refactor/15-credentials.md
section 26), `mknod_test`'s device cases (section 27) and `statx` on tmpfs mount roots under the
harness's long work directory (mount points of up to 255 bytes), and `mq_test` (17: POSIX message
queues and the `mqueue` file system, runtime/refactor/28-sysv-ipc.md section 5; the guard has the
10 that run as nobody; `ChangeIpcNamespace` needs IPC namespaces, not there). What the root sweep found and is
not in it: `posix_acl_test` on overlays (a guest cannot mount an overlay), file capabilities (`security.capability`), the other mount cases (`statfs`'s mount flags, `stat` through bind
and overlay mounts, `/proc/PID/mounts` after `chroot`, a user and mount namespace together in
`clone`, overlay), sysfs `rename`, and a job-control case that needs the test to lead no session
(`runtime/refactor/15-credentials.md`, section 11). The committed native results
(`gvisor/oracle/x86_64+root.txt`) are a full run as root on the development machine, but for 56
`socket_inet_loopback_test` cases that wait out their 930 s timeout there (and as nobody too): they
are listed `not-run`, so they count as invalid, and none is in the root guard. The runner of CI is
not root, so `U` compares the worker with them there; locally, so compared, the worker passed all
390 (the cases added since the first 335 were each run once natively and three times under the
worker). Not run on the CI's runner before the commit.

### Nightly full matrix

```
sh tests/external/nightly.sh OUT
```

builds every suite for x86_64 and aarch64, runs every case in every phase-2 cell plus the
`@x86-64-v2` cell, and writes into `OUT`:

- `results/<suite>/<cell>.json`, the format above;
- `summary.json`, for a dashboard:

```json
{
  "format": "vmia-compat-summary/1",
  "generated": "2026-12-04T03:00:00Z",
  "runtime": {"commit": "…"},
  "suites": {
    "ltp": {
      "components": {"ltp": "20260930"},
      "cases": 1552,
      "invalid": {"unsupported": 0, "fail": 0, "build-error": 3},
      "cells": {
        "x86_64-linux-worker-shadow": {"valid": 0, "pass": 0, "expected-fail": 0, "flaky": 0,
                                       "skipped": 0, "regression": 0, "unexpected-pass": 0,
                                       "pass_rate": 0.0}
      }
    }
  },
  "clusters": [
    {"suite": "ltp", "family": "fcntl", "errnos": ["EINVAL"],
     "signature": "fcntl(F_SETLK) with negative l_len: expected EINVAL, got 0",
     "cells": ["x86_64-linux-worker-shadow", "x86_64-windows-wine-shadow"], "cases": ["fcntl14", "fcntl14_64"]}
  ]
}
```

- `summary.md`, the same as a table of pass counts per suite and cell and the twenty largest
  failure clusters.

`pass_rate` is `pass / valid`. A *cluster* groups failing valid cases of one suite by
`(family, errnos, signature, call)`, and lists the cells it occurs in, so a single missing `ENOSYS`
path shows up as one line however many cases and cells it breaks. Clusters drive what to fix
next. The nightly job fails on any regression or unexpected pass, and keeps the JSON as an
artifact so a dashboard can plot `summary.json` over time.

## Phase 2 work order

1. `import.py` and the five components (LTP, gVisor, googletest, abseil-cpp, benchmark), with
   `--check`. Commit the vendored trees alone.
2. `backends.py` out of `suite.py`, behaviour unchanged for the existing cases; add
   `linux-worker` and `windows-wine`.
3. `bridge.py`, `expectations.py`, `matrix.py` and both suite bridges.
4. Check letter `U` and `nightly.sh`.
5. First full baseline on `x86_64-linux-native` against the Linux worker and the
   Windows worker under wine; commit the expectation files; report pass counts per cell and the
   largest failure clusters.

Risks known now: LTP's `configure` for aarch64 with zig is untried; gVisor's `test/util` has never
been compiled with musl here (abseil and googletest are known to work with zig); the number of
gVisor cases (thousands, one process each) makes the wine cell the slowest, so the nightly
budget may need case batching per binary, which the bridge interface allows later without changing
results (a batch that crashes is rerun case by case).

## Phase 2 notes

What the implementation settled:

- **Build keys.** A build directory is keyed by the components' `UPSTREAM.txt` files, the bridge's
  `support/` files, the guest flags, the zig version and the bridge's `build_version`, which a
  bridge raises when it changes how it builds. Changes to case lists or result parsing do not
  rebuild. Sources are compiled with `-ffile-prefix-map` relative to `tests/external`, so the
  binaries do not depend on where the checkout is.
- **LTP layout.** The bridge links every built executable into `ltproot/testcases/bin` of the
  build, LTP's installed layout, so `LTPROOT` finds the helpers a test copies as resource files.
  `LTP_RUNTIME_MUL=0.1` caps the long-running stress loops (`.runtime`) for every cell alike. The
  NUMA directories (`mbind`, `migrate_pages`, `move_pages`) need `testcases/kernel/lib`, which the
  rule set does not import, and are build errors, as are `fmtmsg` and `timer_create` (musl).
- **LTP results.** Only a signal is a `crash`: a new-API test that stops in its library's setup
  exits with `TBROK` before printing a summary, and that is `broken`. The test's own name is taken
  out of the signature, so the same setup failure in many tests is one cluster.
- **gVisor build.** Library sources that do not compile (abseil's Windows and test-only files) are
  left out of the archives. About 30 of the 258 test binaries do not compile against musl's headers
  (`prctl_mm_map` and `ethhdr` defined twice, `pread64`, `W_EXITCODE`, `sigval_t`); they are
  build errors, invalid in every cell. A binary that does not build or cannot list its cases is one
  case `<binary>:*`.
- **Run root.** `R` is a fresh directory under `/tmp` (`VMIA_EXTERNAL_TMP`), with the bridge's
  `staged` part of the build hard-linked in, because the work directory need not be reachable by
  uid 65534. The Linux worker is copied there too. A case is killed with
  its whole session.
- **Time limits.** A case's hard limit in a cell is its own timeout, or, when its native duration
  is known, at most ten times that plus 30 s if that is less (`matrix.time_limit`), times the
  cell's multiplier, plus 30 s: a guest that hangs costs seconds, not the five or fifteen minutes
  a gVisor `medium` or `large` test may need.
- **Memory limit.** A case's processes may use at most a quarter of the host's memory, counted as
  the sum of their `Pss` (`backends.MEMORY_SHARE`, checked once a second); the runner stops one
  that uses more and records `crash` with the signature `runner: more than 1/4 of the memory (…)`,
  and a batch it stops runs again case by case. LTP's `futex_cmp_requeue01` forks 1000 waiters:
  natively that costs little, but under wine each is a wine process of about 20 MB, and before
  this limit it took the machine's memory and the kernel killed every run on it. A limit on the
  number of processes stopped that case on every backend; memory stops it only where it is a
  danger.
- **Streams.** A case ends when its first process exits: the runner then kills the rest of its
  session and reads its standard streams for at most 2 more seconds (`backends.STREAMS_GRACE`),
  since a daemon in a session of its own may hold them. Wine starts its server and the prefix's
  services (`services.exe`, `rpcss.exe`, …) on the first launch that finds none, as such daemons:
  they kept the streams of the gVisor case that started them, and its batch waited for them
  forever. The wine backend therefore starts them itself, with no streams, before the first case
  (`WindowsWine.start_services`); they end by themselves a minute after the last case, so two runs
  sharing the prefix need not agree on who stops them.
- **Batches.** gVisor's cases of one binary run as one gtest process (up to 64 cases and 6000 bytes
  of names, for the Windows command line), as a Bazel shard runs them; the output is cut at the
  `[ RUN ]` and end markers into each case's own `Completed`, and every case a batch leaves
  undecided (it crashed, hung or ran out of time) runs again alone. Without batches a wine cell of
  14,000 gVisor cases takes hours. LTP cases always run alone.
- **Native cache.** `WORK/native/<suite>-<arch>.jsonl`, keyed per case by the binary's digest, the
  invocation in a fixed layout, the kernel release and the uid (`matrix.CaseKeys`).
- **Resuming.** Every batch's records are written through as it finishes (`matrix.RecordLog`): to
  the native cache, and for any other cell to its journal, `WORK/journal/<suite>/<cell>.jsonl`,
  removed when the cell finishes. A run of a cell that was stopped (killed, its machine restarted:
  a full gVisor cell under wine takes hours) takes the journal's records and runs only the rest.
  A journal record is keyed like the native cache plus the cell, `--repeat` and the runtime (its
  commit and any change to `runtime/` on top of it), so a changed runtime or case runs again.
- **Committed oracle.** `<suite>/oracle/<arch>.txt` holds the native results of the last full
  baseline: a line `<status> <seconds> <case id>` per case that does not pass natively or takes 2 s
  or more; every other case passed quickly. `--update-expectations` on a full run rewrites it
  (`matrix.py oracle NATIVE_JSON` writes it from a stored result). A host that cannot run the
  native cell (macOS, Windows, a container without the right architecture) uses it instead of
  failing, and `--oracle committed` uses it anywhere, so no native run is needed. On a Linux host
  of the architecture the local native run stays the default oracle, since the host kernel decides
  some cases.
- **Vendored files.** In a git checkout, a tree's digest covers the files git does not ignore:
  LTP's `configure` writes `include/lapi/syscalls.h` into its own source tree, which LTP's
  `.gitignore` lists, and that build product must not make `import.py --check` fail.
- **Check `U`.** (`M` went to the cross-host snapshot check, `tests/migrate`.) It runs in
  check_build's second stage, beside `L`, `S`, `N` and `M`. The two suites run side by side, each
  with a quarter of the CPUs, and each builds its smoke subset for aarch64 after its x86-64 cells;
  the worker builds under `OUT/U/backends` are taken in turns (a file lock). `U` is in `--full`
  (CI, and merges into the main branch), not in the development level (`--all-quick`): a cold run
  builds both suites, which takes minutes. The default level picks it when `tests/external/`,
  `tests/elf-runtime/backends.py` or `suite.py` changed. The full matrix stays opt-in:
  `nightly.sh`.
- **Expectations.** In a run narrowed by `--subset` or `--case`, entries that match none of the
  selected cases are not reported stale; the full run checks them, and `--update-expectations` on
  a full run removes them. `--update-expectations` writes `<binary>:*` when every case of a gVisor
  binary fails.
- **Summary.** Besides the clusters (family, errnos, signature, call), `summary.json` has
  `by_message`, `by_call`, `by_family` and `by_errno`: the failing cases, and the case and cell
  pairs, per signature, per failing call and its errnos, per syscall family and per errno named,
  largest first; `summary.md` prints the four tables after the clusters. One root cause (a setup
  step every test shares) is one `by_message` row however many families it breaks. `by_call` keeps
  what a signature normalises away: `socket(1, 5, 0) EAFNOSUPPORT` is a missing SOCK_SEQPACKET,
  `getsockopt(_, 6, 9, _, _) ENOPROTOOPT` a missing TCP option, `shmget() ENOSYS` a missing syscall
  (`bridge.py`, `failing_call`).
