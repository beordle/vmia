# 53 合并队列，以及个人账号下的替代：PR 门禁

main 只经 pull request 变化，合入前在项目 runner 上跑全套。本文是设计、规则集的设定和没做的事。

## 1. 为什么

以前的规矩是"本地跑绿 A、C、E、G、L 才推 main"。开发容器只有 4 核，又同时跑着多个会话，一组检查
半小时以上，还常被负载挤出超时；改动只能一批一批串行合。项目自己的 runner（AMD EPYC、Windows 真机）
强得多。把"合入前跑全套"挪到 runner 上，并保证红的进不了 main。

## 2. 合并队列不可用，现在用 PR 门禁

GitHub 的合并队列只给组织拥有的公开仓库（或 Enterprise Cloud 的私有仓库）；`beordle/vmia` 在个人
账号下，规则集里没有这一项。所以现在是 PR 门禁：

1. 改动在本仓库的一个分支上做；本地至少跑 A 和改到的字母。
2. 推分支，开进 main 的 pull request，打开 auto-merge（REST：`PUT .../pulls/N/ccr/auto_merge`）。
3. `runtime.yml` 在 pull request 与 main 的合并提交（`refs/pull/N/merge`）上跑 `suites`：Linux 全套、
   Go、Windows 真机、跨主机迁移；`merge queue` 等它结束，全绿才绿。`ci.yml` 的 `linux` 在 GitHub
   托管 runner 上汇总各检查字母和 L 的分片（第 6 节）。
4. 两个必需的检查都绿，auto-merge 把它合进 main。
5. main 上的 push 再跑一次全套，加上 macOS（`macos-cross`）、平台探针和能力表：这些是 main 的记录，
   macOS 在第一次全绿之前不挡合入。

和合并队列的差别：检查跑在 pull request 开出时的 main 上。两个 pull request 各自绿、合在一起才坏的
情况，PR 门禁拦不住，由 main 的 push 运行发现。规则集不要求"分支必须是最新的 main"：那会让每次合入
后其余 pull request 全部重跑，runner 是共用的。

仓库转到一个组织下以后（名字定了再做），在规则集里加 "Require merge queue"：`merge_group` 的触发、
`merge queue` 检查和守门脚本都已就绪，不用再改。

## 3. 规则集（main）

- 必须经 pull request，0 个批准（维护者自己就是作者）；只允许 merge 方式；
- 必需的检查：`merge queue`、`linux`，来源 GitHub Actions；
- 不允许强推、删除；绕过名单为空。紧急时由仓库管理员在网页上暂时停用规则集。

## 4. runner 的安全

守门脚本（`.github/runner/guard.sh`、`guard.ps1`）对 `runtime.yml` 另外放行两种事件，都要求本仓库、
维护者本人（`GITHUB_ACTOR_ID` 2276098、`GITHUB_TRIGGERING_ACTOR` beordle）：

- `pull_request`：ref 是 `refs/pull/N/merge`，pull request 的 head 仓库就是本仓库（id 1494010421），
  base 是 main。本仓库的分支只有维护者能推，fork 的 pull request 一律拒绝；外人的改动由维护者读过后
  搬到本仓库的分支再开 pull request。
- `merge_group`：ref 是 `gh-readonly-queue/main/pr-N-<40 位 sha>`（有队列以后）。

`tests/release/runner_policy.py` 覆盖这些情况。另外，main 上的 `schedule` 和 dispatch 放行
`perf.yml`（夜间性能矩阵，`55-perf-matrix.md`），它不在队列里，也不写任何东西。

## 5. 没做的、没验证的

- 第一次 PR 门禁运行之前，`pull_request` 事件里 `GITHUB_TRIGGERING_ACTOR` 是推分支的维护者，按文档推断；
  若不是，`suites` 被跳过，`merge queue` 失败，不会合入（失败是安全的一侧）。
- pull request 上跑一遍全套，进 main 后又跑一遍：runner 上重复一次。之后 main 的 push 可以只跑 macOS、
  探针和能力表。
- macOS 的 job 不在合入前；它们第一次全绿后再加进去。

## 6. What runs where: the project's runners and GitHub's

The work is split by **whether its result depends on the machine**, not by how heavy it is.

- **The project's runners alone** (the 32-core AMD EPYC Linux machine and the Windows machine;
  trusted, behind the job-start hook; `runtime.yml` → `suites.yml`): what gives the same answer on
  any machine. Every host's build (B, C, D, G, W, the WebAssembly modules), the sanitizer and leak
  builds (K), fuzzing and static analysis, LTP and Go (U), the Windows runner's job and the
  migrations between hosts. `vmia:ci-linux` there also runs E, X and L, as before: the queue's
  candidate gets everything there. Unchanged by this section.
- **GitHub's hosted runners as well** (`ci.yml`; free for a public repository; 4 vCPUs; another
  CPU and kernel each time, Intel or AMD): what depends on the CPU or the kernel. The core unit tests
  (E), the translators' tests and their instruction differentials (X: `tests/arch`, with the
  aarch64 guests under qemu-aarch64), and the Linux guests (L: `tests/linux/run.sh`, whose
  `shadow-compat-fuzz*` cases pick their vector instructions from what the CPU has). The fixed
  runner always shows the same CPU; three bugs in one day came out on hosted ones only. Pull
  requests from forks run this set alone: they never reach the project's runners (section 4,
  `.github/runner/README.md`).
- **Also hosted, though machine-independent**: the quick checks that a pull request from a fork
  must not go without until the queue, since it has no other run of them: A (layout, workflows with
  actionlint, environment variables, core with the host compiler), the builds for every host (B:
  macOS objects; C, D: the Windows x64 and ARM64 workers; G: macOS and iOS links; W: the Windows
  host layer tests) and R (retired snapshot formats). Each was 1.5 to 12 minutes inside the old
  single job, under the others' load. Of `--all-quick` (A B C D E G H I V W X L R) only V (vmia.wasm
  built and run in Node, 17 minutes there) is left to the project's runners on x86-64; H (the browser
  page) and I (Apple Silicon) skipped on hosted runners before and still would.

### 6.1 The hosted jobs

`ci.yml`'s `hosted` job is a matrix of one job per letter, and L in four shards, all at once; each
calls `.github/actions/hosted-check`, which prints the CPU (`model name` and its flags), installs
zig (and qemu-user for X on x86-64), unpacks Alpine's minirootfs (checked against its SHA-256) for
L, and runs `check_build.sh --only LETTER` with `LINUX_TEST_SHARD=I/4` for a shard. The failures
and flakes go into the job's summary (`tests/flaky/flaky.py report`), the output of a failed check
into an artifact.

| Job | Runs | Runner |
| --- | --- | --- |
| `A`, `B`, `C`, `D`, `G`, `W`, `R (ubuntu-24.04)` | those letters of `check_build.sh` (A with actionlint 1.7.9, pinned by SHA-256) | ubuntu-24.04 |
| `E (ubuntu-24.04)` | `tests/core`, `tests/cli`, the flaky self-test | ubuntu-24.04 |
| `X (ubuntu-24.04)` | `tests/arch/run.sh x86_64` and `aarch64` (guests on three CPUs of qemu-aarch64) | ubuntu-24.04 |
| `L I/4 (ubuntu-24.04)` | the I-th shard of `tests/linux/run.sh` and of L's other steps | ubuntu-24.04 |
| `linux` | passes when every job of `hosted` did: the check the ruleset requires | ubuntu-24.04 |
| `E`, `X`, `L`, `V (ubuntu-24.04-arm)` | section 6.3 | ubuntu-24.04-arm |
| `macos-xcode` | the Xcode build, compile only | macos-15 |

`linux` keeps its name so that the ruleset (section 3) stays as it is: it `needs` the matrix and
fails unless the matrix's result is `success`.

Time. Before the split one job ran `--all-quick` (A B C D E G V W X L R on four CPUs at once):
about 40 minutes, L alone 15 of them under the others' load. Now each job has its four CPUs to
itself. Measured on a 4-CPU container (not a hosted runner): check L whole takes 217 s with warm
caches (15 s of build, three minutes of guests, 15 s of L's other steps); `check_build.sh --only L`
with `LINUX_TEST_SHARD=I/4` took 57, 71, 99 and 76 s; X alone 235 s, E 70 s. On a hosted runner the
build is cold unless the daily cache is there (the old single job's log does not separate it), and
the runners are slower than that container: the expected wall time of `ci.yml` is that of its
slowest job, G, W, X or a shard of L, guessed at 10 to 15 minutes against about 40 before; only a real
run says.

### 6.2 Shards of check L

`LINUX_TEST_SHARD=I/N` (`tests/linux/shard.sh`) makes `tests/linux/run.sh` run only the tests whose
key falls to shard I: the CRC of the key (POSIX `cksum`) modulo N, plus 1. Every shard builds
everything (the worker, the guest programs); only the running is shared out. The key is the test's
**family**, the first word of its name after the engine's prefix `shadow-` (`shadow-compat-fuzz-smc`
→ `compat`, `park-native` and `park` → `park`): the tests of a family share files (the native run
they are compared with, a snapshot they restore, the layers they reuse), and a hash of the name
alone split 40 of them from what they read. A test that reads what another family wrote is put in a
group with it (`shard_group NAME` ... `shard_group`). L's steps beside the guests
(`check_globals.sh`, `tests/migrate/hosts.sh`, the coding agent, the managed handoff, the
installer, `tests/vdebug`) are keyed by their own names in `check_build.sh`.

Properties: each test is in exactly one shard (the hash is a function of the key); a shard's tests
do not change when tests are added elsewhere; `OUT/selected.list` names every test a run had, so
that the union of the N shards' lists can be compared with an unsharded run's. Checked locally
(4 CPUs, Alpine's root): the four shards passed 161, 260, 196 and 249 tests, 866 together, as the
unsharded run; their `selected.list`s hold 425 names, none twice, the same as the unsharded run's.
Keyed by name alone, 40 tests failed for want of a file another shard wrote; keyed by family, one
(`shadow-program-machine` reads `shadow-snapshot-confined`'s snapshot), now in a group. Each of
L's other steps ran in exactly one shard; `LINUX_TEST_SHARD=5/4` fails check L at once.

### 6.3 Linux ARM64

`ubuntu-24.04-arm` is a machine the project has no other of (the self-hosted machines are x86-64
and an M1 Mac). What is meaningful there, as `check_build.sh` runs it on an AArch64 Linux host:

- **E**: the core and command-line unit tests, built and run natively by gcc for AArch64.
- **X**: the aarch64 translator's tests; its `guest_*.c` and `engine_*.c` natively on the CPU
  (`cpus=host`, not qemu), so the translated code meets a real Neoverse core's memory model and
  LSE; and `test_ir_diff.c`, the IR front end and interpreter against the CPU itself, which runs
  nowhere else but the Mac (it says it skipped on x86-64). The x86-64 translator tests need an
  x86-64 host and are skipped.
- **L**: `tests/linux/aarch64.sh`: the Linux AArch64 worker (`build_linux.sh --arch aarch64`),
  until now run only inside a QEMU system VM by hand (`moon run vmia:live-linux-aarch64-qemu`), runs
  tests/linux programs that build for AArch64 against their native runs, threads, a snapshot taken
  and restored, and Alpine aarch64's busybox from its directory and from a pack.
- **V**: vmia.wasm in an AArch64 Node 22: V8's other back end under the x86-64 IR interpreter.
  V's comparisons with native x86-64 runs say they skipped there.

What cannot run there: L's x86-64 suite (`tests/linux/run.sh`: the x86-64 worker runs on an
x86-64 host only), `--debug interp` (the x86-64 worker's engine), K, and the native x86-64 answers.

Before this change none of it had run on an AArch64 Linux machine. In an x86-64 container, with
qemu-user as the AArch64 CPU (binfmt_misc) and `uname -m` answering aarch64, E passed (95 core
tests) and X passed (40 aarch64 tests, `test_ir_diff` 2600 cases against qemu's CPU); for that,
`arch-aarch64-tests` gained the IR (`ir`, `ir-aarch64`, sources.txt) and the tests link with
`-lm`. L could not run there: the worker refuses to start under qemu-user ("must be a
position-independent executable loaded above the guest arena"), and qemu-user fails some native
runs (vfork, pidfd); the script's own logic was checked so far. V was not tried. So the `arm64`
job is not among `linux`'s `needs`: its failures are shown, red, and gate nothing. Once it has been
green, add it there.

The first run on GitHub's ARM64 runner (pull request 17: Neoverse-N2, 4 CPUs, Azure's kernel 7.0)
passed V and failed E, X and L. What each was, and what was done (90-known-defects.md, "Linux
ARM64"):

- E, `test_image`: the test planned the host's `/usr/bin/true` as an x86-64 program. It now takes
  the machine from the file's ELF header; checked by building the test for AArch64 and running it
  under qemu-aarch64 with an AArch64 `true`.
- X, `guest_window(host)`: in three or four of 1500 cases a mode, a 32-bit store-exclusive in the
  window failed where the same one without it succeeded, in all three attempts. The architecture
  lets the exclusive monitor be lost at any time and qemu never loses it, so a case with a
  store-exclusive that differs now runs again, up to eight times, and fails only if it differs
  every time. Whether that is all, or the window loses the monitor every time on a real core, only
  the next run on that runner says; if it still fails, it is a defect of the window's exclusives.
- L, `pidfd` and `pidfd-native`: `gated_thread_clone` had x86-64 assembly alone (ENOSYS elsewhere);
  it has AArch64's now. `fork-file` and `fork-file-native`: the code `recycled` writes and calls was
  x86-64's; it is AArch64's there now, with the instruction cache cleaned. Both build for AArch64
  here; their AArch64 runs were not seen to pass.
- L, `alpine-release` and `alpine-sh` (Alpine's busybox from its directory): the worker ended with
  `SIGBUS`, while from a pack (copied, not mapped) the same busybox ran. The AArch64 guest's pages
  are 16 KiB, the runner's 4 KiB: a mapping of a file's last guest page maps host pages wholly past
  the file's end, and touching them (the loader zeroing a bss, or the guest) faults. Fixed in the
  Linux host's memory (`linux_memory_zero_tail`, host/linux/memory.h): those pages are anonymous
  zeros, as Linux with 16 KiB pages shows them. Checked by a program that maps a 5000-byte file as
  16 KiB pages on this x86-64 machine; the AArch64 worker builds; its run on the ARM64 runner is
  still to be seen.

### 6.4 The daily run

`ci.yml` on a schedule (04:41 UTC) runs the hosted set on `ubuntu-22.04` and `ubuntu-24.04`, and
the ARM64 set: older and newer kernels and C libraries. It gates nothing; a failure makes that run
red, on main's page of runs.

### 6.5 Caches

Each hosted job keeps the cache of objects (`tools/objects.sh`) and zig's global cache in
`actions/cache`, keyed by runner, letter and zig's version. Only the daily run on main saves one,
built from nothing (it restores none): a pull request's run, a fork's included, only reads, so it
cannot put objects into a cache that main's runs use, and a cache is one build, never an
accumulation of every commit's. A job that finds no cache builds from nothing, as before.

### 6.6 Not done, not verified

- No hosted run of this layout yet: the times above are a container's, the jobs' `if`s and the
  matrix are checked by actionlint alone.
- The ARM64 jobs ran once, before the fixes of section 6.3; the fixes have not run there.
- `ubuntu-22.04`'s qemu-user (6.2) may lack a CPU model X names (`neoverse-n1`); the daily run will
  say.
