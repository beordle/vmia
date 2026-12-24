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
2. 推分支，开进 main 的 pull request；auto-merge 由 `auto-merge.yml` 替它打开（2.1 节），也可以
   手动打开（REST：`PUT .../pulls/N/ccr/auto_merge`）。
3. `runtime.yml` 在 pull request 与 main 的合并提交（`refs/pull/N/merge`）上跑 `suites`：Linux 全套、
   Go、Windows 真机、跨主机迁移；`merge queue` 等它结束，全绿才绿。`ci.yml` 的 `linux` 在 GitHub
   托管 runner 上汇总各检查字母和 L 的分片（第 6 节）。
4. 两个必需的检查都绿，auto-merge 把它合进 main。
5. main 上的 push 再跑一次全套，加上 macOS（`macos-cross`）、平台探针和能力表：这些是 main 的记录，
   macOS 在第一次全绿之前不挡合入。

和合并队列的差别：检查跑在 pull request 开出时的 main 上。两个 pull request 各自绿、合在一起才坏的
情况，PR 门禁拦不住，由 main 的 push 运行发现。规则集不要求"分支必须是最新的 main"：那会让每次合入
后其余 pull request 全部重跑，runner 是共用的。

### 2.1 auto-merge 自动打开

仓库设置只"允许" auto-merge，GitHub 不会替哪个 pull request 打开它。`.github/workflows/auto-merge.yml`
在 pull request 开出（或重开、从草稿转为就绪）时替它打开，条件是：进 main、分支在本仓库、不是草稿、
作者有写权限（`OWNER`/`MEMBER`/`COLLABORATOR`）。fork 的 pull request 和草稿不动。打开 auto-merge 只是
"检查全绿就合"，必需的检查一个不少。

- 用 `pull_request`，不用 `pull_request_target`：公开仓库上 GitHub 默认拒绝 `pull_request_target`，
  要在 Actions 策略里另行放开（第一次运行就是 startup failure，注解原话如此）。本仓库分支的 pull request
  在 `pull_request` 下拿得到仓库的 secret；fork 的拿不到，条件本来也不理它。作业不 checkout、不运行
  pull request 的任何代码，跑在 GitHub 托管的 runner 上，不经过项目 runner 的守门脚本。
- 用维护者的令牌（secret `AUTO_MERGE_TOKEN`，fine-grained，只给本仓库 Pull requests 与 Contents 的读写），
  不用 `GITHUB_TOKEN`：由 `GITHUB_TOKEN` 打开的 auto-merge，合入算 Actions 机器人的推送，GitHub 不为它
  启动任何工作流，main 上的全套、macOS 和官网部署就都不跑了。没有这个 secret 时作业失败并说明原因，
  不会悄悄退回 `GITHUB_TOKEN`。
- 没做的：草稿转为就绪之外，事后手动关掉的 auto-merge 不会再被打开（作业只在上面三个事件触发）。
- 没验证的：secret 已配；改用 `pull_request` 后第一次真正运行，是这一改动合入之后的下一个 pull request。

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

`ci.yml`'s `hosted` job is a matrix of seven jobs, all at once: the short letters several to a job,
X alone, and L in four shards. Each calls `.github/actions/hosted-check`, which takes one letter, a
list of letters separated by commas (`A,B,C,D,E,R`), or a shard (`L I/4`); it prints the CPU
(`model name` and its flags), installs what the letters need (actionlint and PyYAML for A, zig,
qemu-user for X on x86-64), unpacks Alpine's minirootfs (checked against its SHA-256) for L and V,
and runs one `check_build.sh --only LETTERS`, with `LINUX_TEST_SHARD=I/4` for a shard.
`check_build.sh` runs the letters of a stage at once and prints a line of result for each
(`check E: ok [70s]`), which goes into the job's summary; the failures and flakes go there too
(`tests/flaky/flaky.py report`), and the output of a failed check into an artifact.

| Job | Runs | Runner |
| --- | --- | --- |
| `A,B,C,D,E,R (ubuntu-24.04)` | A (with actionlint 1.7.9, pinned by SHA-256), the macOS objects (B), the Windows x64 and ARM64 workers (C, D), `tests/core`, `tests/cli` and the flaky self-test (E), the retired snapshot formats (R) | ubuntu-24.04 |
| `G,W (ubuntu-24.04)` | the macOS and iOS links (G), the Windows host layer's tests (W) | ubuntu-24.04 |
| `X (ubuntu-24.04)` | `tests/arch/run.sh x86_64` and `aarch64` (guests on three CPUs of qemu-aarch64) | ubuntu-24.04 |
| `L I/4 (ubuntu-24.04)` | the I-th shard of `tests/linux/run.sh` and of L's other steps | ubuntu-24.04 |
| `linux` | passes when every job of `hosted` did: the check the ruleset requires | ubuntu-24.04 |
| `E,X,L (ubuntu-24.04-arm)`, `V (ubuntu-24.04-arm)` | section 6.3 | ubuntu-24.04-arm |
| `macos-xcode` | the Xcode build, compile only | macos-15 |

A pull request gets 11 jobs: seven of `hosted`, two of `arm64`, `macos-xcode` and `linux`.

Why not one job per letter. GitHub's free plan runs at most 20 hosted jobs at once for the whole
repository. One job per letter gave a pull request 19 (13 of `hosted`, four of `arm64`,
`macos-xcode`, `linux`): with five pull requests open, every run waited in the queue for runners,
main's pushes included. Most of those jobs were short: in the run of pull request
`claude/ci-split` (run 49305906212) A took 0.6 minutes, B 0.8, D 1.0, E 1.4, C 1.5, R 1.5, W 3.0, G
3.6, and of each about half a minute was the job's setup (checkout, zig, the cache); the long ones
were X (5.4) and the shards of L (3.3, 6.0, 8.8, 4.9). So the short letters share a job, balanced
so that none is longer than the slowest shard: `A,B,C,D,E,R` (about 6 minutes of work alone) and
`G,W` (about 6). X and the shards of L keep a job each: they are the long ones and the ones whose
result depends on the machine, so a failure there names its job. On ARM64, E, X and L (1.1, 2.5
and 2.1 minutes) share a job and V (6.0) keeps its own. The slowest job is still a shard of L;
these sums are estimates from one run, and only a real run says what sharing four CPUs among the
letters of a stage costs.

Superseded runs. `ci.yml`'s and `runtime.yml`'s `concurrency` puts the runs of one pull request in
one group, `cancel-in-progress` only for the event `pull_request`: a newer push cancels the run of
the older head, and `runtime.yml`'s `merge queue` then reports on the newest head. Pushes to main
share one group per workflow (`ci-push-main`, `runtime-push-main`), without `cancel-in-progress`:
one run goes on, and since GitHub keeps one pending run a group and cancels the older pending one,
a burst of merges is checked once more at its newest commit, not once per merge. That is the
trade: not every commit of main keeps a run of its own as a record, but each reached main through
a pull request whose checks passed, and the newest is checked whole. Before this, nine merges in an
afternoon queued nine full `runtime` runs on the project's two Linux runners (about an hour each)
ahead of the pull requests' gate runs, and nine `ci` runs of twenty jobs against GitHub's twenty
concurrent hosted jobs. Every other run (a queue candidate, the daily run, a dispatch) is in a
group of its own, keyed by its run's id: it is never cancelled, and never held back as a pending
run. `suites.yml` is called by those two (and by
`regression.yml`, whose own group is by ref) and has no group of its own.

`linux` keeps its name so that the ruleset (section 3) stays as it is: it `needs` the matrix and
fails unless the matrix's result is `success`.

Time. Before the split one job ran `--all-quick` (A B C D E G V W X L R on four CPUs at once):
about 40 minutes, L alone 15 of them under the others' load. Now X and each shard of L have their
four CPUs to themselves. Measured on a 4-CPU container (not a hosted runner): check L whole takes 217 s with warm
caches (15 s of build, three minutes of guests, 15 s of L's other steps); `check_build.sh --only L`
with `LINUX_TEST_SHARD=I/4` took 57, 71, 99 and 76 s; X alone 235 s, E 70 s. On a hosted runner the
build is cold unless the daily cache is there (the old single job's log does not separate it), and
the runners are slower than that container: the expected wall time of `ci.yml` is that of its
slowest job, X or a shard of L, guessed at 10 to 15 minutes against about 40 before. The first
hosted runs with one job per letter had a shard of L as their slowest job, at 9 to 10 minutes.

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
`actions/cache`, keyed by runner, the job's letters (`ABCDER`, `GW`, `X`, `L`) and zig's version;
the shards of L share one. Only the daily run on main saves one,
built from nothing (it restores none): a pull request's run, a fork's included, only reads, so it
cannot put objects into a cache that main's runs use, and a cache is one build, never an
accumulation of every commit's. A job that finds no cache builds from nothing, as before.

The project's own runners keep their caches between jobs. zig never removes anything from its own,
and on 2026-12-24 the Linux machine's disk was full and no pull request could merge. The set-up step
of every job on them (`setup-moon-zig`) runs `tests/release/runner_clean.sh`: over 20 GiB (measured
at most every six hours), zig's cache is removed whole and that job builds from nothing. It also ends the guests an earlier job left, which
the runner's own clean-up does not find: it looks for a variable in a process's environment, and a
guest's worker has none of the caller's. `linux` jobs end after 60 minutes instead of GitHub's six hours.

### 6.7 The Linux suite in three shards, and letters that may not skip

`suites.yml`'s `linux` job ran `vmia:ci-linux` on one runner. Each runner's service has six CPUs
(`CPUQuota=600%`), and the suite's tasks (K, J, F, the quick letters, the unit tests, Node's
wasm) shared them. A passing run took 23 minutes (#49: K 19 min, check-linux-quick 18.5 min, J
16 min, all at once), and a pull request waited that long behind it. The AMD machine has three
runners for this repository since 2026-12-15 (`vmia-main-seoul-linux-x64`,
`vmia-seoul-linux-x64`, `vmia-seoul-linux-x64-3`): each is its own user and home, behind the same
job-start hook, the same isolation and the same limits, and none sees another's home.

- The job is a matrix of three shards, one moon task each (`moon.yml`):
  - `ci-linux-1`: K, F and the core unit tests (clang, ASan, TSan);
  - `ci-linux-2`: J, and V, X and H (`check-linux-quick-wasm`);
  - `ci-linux-3`: the other quick letters (`check-linux-quick-rest`: A B G C D E W L R), `check-quick` and Node's wasm.

  Together they are `vmia:ci-linux`, which still runs everything on one machine. A run with
  `letters` runs them in the first shard alone. Logs and flaky records are per shard
  (`logs-linux-N`, `flaky-linux-N`, `flaky-history-v1-N-*`).
- **`check_build.sh --require LETTERS`**: a required letter that would skip fails instead. The
  suites require every letter they run (`CHECK_REQUIRE`), since the project's runners have the
  tools. Two of the three runners had no Playwright: H said "skipped (no Playwright)" and the gate
  passed (#49's run) without a browser page tried. Both now have Playwright 1.66 and its Chromium,
  the same as the first.
- **H fails at once when the page's worker does not start.** `worker.mjs` loads its modules by
  `import()` and says `fatal` when one fails; it says `started` once they are in, and what the
  page sent meanwhile waits for the handler. `page.mjs` takes `fatal`, or an error event before
  `started`, as the worker's failure to start: it says so and sets `globalThis.vmiaWorkerFailed`.
  An error event after `started` is one exception of a session that goes on: WebKit raises one when
  a saved link opens, and the session recovers. Every wait in `tests/web/page.mjs` fails on that
  global at once, and the waits' own timeouts are unchanged.
  - A broken page cost about 28 minutes of waits (five prompts of 180 s, five desktops of 120 s:
    main after #36).
  - A worker made to import a missing module now fails H in 46 s in all three browsers. Each case
    names the missing file. Before, it took 1621 s.
  - Firefox fires no error at a Worker whose static import fails, so its users were told "Starting
    Linux in this tab…" for ever. They are now told what failed.

Not measured yet: the shards' times. They are balanced from #49's per-task times taken under
shared CPUs, and the first run will tell. The two halves of check-linux-quick each build the Linux
worker; the shared cache of objects (`tools/objects.sh`) is per runner.

### 6.6 Not done, not verified

- No hosted run of the jobs that share letters yet (section 6.1): their times are sums of one run's
  jobs, their `if`s and the matrix are checked by actionlint alone, and the first runs build
  without a cache until the daily run on main saves one under the new keys.
- The ARM64 jobs ran once, before the fixes of section 6.3; the fixes have not run there.
- `ubuntu-22.04`'s qemu-user (6.2) cannot run X's aarch64 guests: QEMU before 8.0 keeps a descriptor
  for every page a guest reserves, and the engine's windows (2^40 bytes, chunked) took it past 9 GiB
  in seconds (6.2 and Debian 12's 7.2, by hand); the first daily run's X there was killed by the
  hosted machine running out of memory, twice. `tests/arch/run.sh` now skips those guests below 8.0
  and says so; on `ubuntu-22.04` X runs its translator tests and the host-emit tests alone.
