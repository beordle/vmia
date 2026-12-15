# 55 性能矩阵

平台 × CPU × 典型负载的 vmia/native 比值，由 CI 持续刷新，每个系列保留最近 10 轮，README 嵌一张小图。
本文是它的设计、取舍、没覆盖的和没验证的。代码：`.github/workflows/perf.yml`、`tests/perf/matrix.py`
（单元测试 `tests/perf/test_matrix.py`，check A 跑）、`tests/perf/bench.py run --matrix ci`。

## 1. 量什么

`bench.py run --matrix ci`：native 与一个 vmia 配置交错运行（`tests/perf/README.md`，"Methodology"），
`--repeat 5`，用例是 `workloads.CI`：

| 类 | 用例 |
| --- | --- |
| 启动 | `start.static` |
| 系统调用 | `sys.getpid`、`sys.pipe-rw` |
| 进程 | `proc.fork-exit-wait`、`proc.fork-exec` |
| 内存 | `mem.page-fault` |
| CPU（翻译后代码） | `cpu.fib`、`cpu.dispatch`、`cpu.interp`、`cpu.jcc` |
| I/O、网络 | `io.small-files`、`net.tcp-latency` |

一轮的数是 bench.py 的 `ratio_to_native`：同一台机器、同一次运行里 vmia 中位数 / native 中位数（越高越慢；
吞吐量用例取倒数，仍是越高越慢）。比值让 CPU 的快慢大体相消，不同机器之间才可比。噪声沿用 harness 的判定
（变异系数超限、校准探针漂移），每轮的 `noisy` 原样保存。

全选这些用例的理由：都在 bench 自己的根里（静态 musl 程序），不需要 benchmark rootfs，也不需要 root；
每类至少一个，覆盖 README 里给出的几个结论（计算 1.1–2×、系统调用、fork 约 10×、fork+exec 约 20×）。
`app.*`（真实负载）需要 `rootfs.py` 建的 rootfs：要 root、要网络、要几分钟，且 Alpine 镜像换掉钉住的版本时会
失败，所以先不进 CI 集（第 6 节）。

`--rootless`：native 不 `chroot`，直接在宿主路径上跑同一批程序（`/bench/...` 参数换成宿主路径，与 QEMU
比较器的做法一样），不 mknod、不挂 `/proc`。项目 runner 的服务是 `NoNewPrivileges=yes`、能力集为空
（`.github/runner/service.conf`），没有 root 也拿不到；托管 runner 有 sudo，但为了各系列一致，同样用 rootless。
程序和参数不变，chroot 与否对这些用例的耗时影响可以忽略（它们不按路径解析 `/` 之外的东西）。

## 2. 系列

系列键 = 平台 + 架构 + CPU 型号（规整后）+ runner 类型：

```
linux-x86_64-amd-epyc-7763-hosted
linux-aarch64-neoverse-n2-hosted
wasm-node-x86_64-amd-epyc-7763-hosted
linux-x86_64-amd-epyc-9754-self-hosted
```

- 平台取 vmia 配置的 `backend`（`linux`、`wasm-node`）；架构取宿主的 `uname -m`；
- CPU 型号取 `/proc/cpuinfo` 的 `model name`，AArch64 没有这一行时取 `lscpu` 的 `Model name`（Neoverse-N2）；
  规整：小写，去掉 `(R)`、`(TM)`、`CPU`、`Processor`、`N-Core`，`@ 2.30GHz` 留下频率（虚拟机里被遮掉的型号
  `Intel(R) Xeon(R) Processor @ 2.30GHz` 只剩它可分），其余非字母数字换成 `-`；
- GitHub 托管 runner 每次抽到的 CPU 不同（Intel 或 AMD 的几种型号）：型号是键的一部分，所以每种型号自成一个
  系列，各自保留 10 轮，而不是把不同 CPU 的轮次混在一起取中位数。代价是托管系列可能有好几列，其中一些很久
  才有一轮；表里给出每个系列的最近日期，落后最新一轮两周以上的标"stale"。

| 系列 | runner | 触发 |
| --- | --- | --- |
| Linux x86-64，托管 | `ubuntu-24.04` | 定时、手动、`v*` 标签 |
| Linux AArch64，托管 | `ubuntu-24.04-arm` | 同上 |
| WebAssembly（Node 22），托管 x86-64 | `ubuntu-24.04`，`--wasm-node` | 同上 |
| Linux x86-64，自托管 AMD EPYC 9754 | `[self-hosted, Linux, X64, vmia]` | 定时、手动（只在 main 上） |
| 同源五法（第 8 节），托管 x86-64 与 ARM64 | `ubuntu-24.04`、`ubuntu-24.04-arm`，作业 `five` | 定时、手动、`v*` 标签 |

WebAssembly 系列是一个单独的作业，自己量 native：每个系列的比值只用同一作业里的 native。
`vmia-wasm` 每次运行都要启动 Node、编译 vmia.wasm，这算在 `start.static` 里（结果的 `startup_note` 写明），
自计时的用例不含。

AArch64：`bench.py` 在 AArch64 Linux 上只开放 `run --matrix ci`：用 `build_linux.sh --arch aarch64`
建 Linux AArch64 worker，客户程序用 `zig cc -target aarch64-linux-musl` 建，vmia 不带 `--cpu`（那个 worker
给客户看宿主自己的 CPU）。engine 统计用的 `--debug shadow-stats` 那次运行若被拒，只记在 `engine_stats.error`，
不影响计时。

## 3. 数据放在哪：`perf-data` 分支

一个孤儿分支，只有数据，永不合入 main：

```
runs/SERIES/STAMP-COMMIT.json   每轮一个文件：bench.py 的 results.json（只留 native 和该配置），加 `matrix` 块
BENCHMARKS.md                   矩阵表：行 = 用例，列 = 系列；单元格 = 保留轮次比值的中位数、最小–最大、轮数
summary.svg                     几个代表用例（cpu.interp、cpu.fib、sys.getpid、proc.fork-exec、start.static）的中位数
summary.json                    同样的汇总（中位数、均值、最小、最大、轮数、noisy 轮数、失败轮数），给机器读
```

`matrix` 块：`schema`（`vmia-perf-matrix/1`）、`series`、`platform`、`arch`、`cpu`、`kind`、`runner`、
`label`、`commit`、`dirty`、`date`、`run_url`。文件名以 UTC 时间戳开头，按名字排序即按时间排序；保留 = 每个系列
目录里只留排序后最后 10 个。`bench.py` 的 host 块里本来就有内核、OS、虚拟化、核数、内存，原样保存。
测量的是有改动的检出（`dirty`）的轮次不收。

为什么用分支而不是提交到 main：

- main 受规则集保护（必须走 PR 和合并队列），每晚一个 PR 不可行；规则集只针对默认分支，`perf-data` 不受限。
- 只有一个作业写这个分支，每次从远端最新状态重新生成表格（表格是 `runs/` 的纯函数），所以没有需要合并的东西：
  推送失败就重新 fetch、重做、再推（最多 5 次）。main 上的任何改动都不会和它冲突。
- 数据不进 main 的历史；`raw.githubusercontent.com/beordle/vmia/perf-data/summary.svg` 是稳定的 URL，README
  直接嵌。
- 先例：能力结果的 `results` 分支（`49-results.md` 第 3、5 节），写法相同。

每轮约 15–30 KB（含每次重复的样本和探针读数；本地一轮 Linux 28 KB、WebAssembly 16 KB）；每个系列最多 10 个文件，删掉的旧轮次留在 git 历史里，
历史增长很慢（连续的轮次之间 git 存增量）。

## 4. CI：`perf.yml`

1. `hosted`（矩阵，三个系列）、`self-hosted`：各自建 worker 和客户程序、跑 CI 集、把 `bench.py report` 写进
   作业摘要，`matrix.py record` 生成本轮文件，上传为工件 `perf-round-*`。它们不持有写权限，从不推送。
2. `publish`：`needs` 上面所有作业，`!cancelled()` 时总是运行，有几个系列的轮次就发布几个（某个系列失败，
   其余照常发布；一轮都没有才失败）。在 GitHub 托管 runner 上，唯一有 `contents: write` 的作业；只检出 main
   （或标签）上的 `tests/perf/matrix.py`；`concurrency: perf-data`，`cancel-in-progress: false`，一次一个。
   分支不存在时（第一次运行）建孤儿分支。提交者是 `github-actions[bot]`。
3. 触发：定时（每天 02:23 UTC）、`workflow_dispatch`、推送 `v*` 标签。不在每次推送 main 时跑：成本和噪声。
   没有 `pull_request` 触发，`publish` 的条件也排除它；fork 上什么都不跑（`repository_id`）。仓库变量
   `VMIA_PERF_PUBLISH` 设为 `false` 可关掉发布。

自托管作业和其它作业一样受两层限制：作业条件（仓库 ID、维护者、ref 是 main、事件是 schedule 或 dispatch），
以及 runner 的 job-start hook。**hook 改了**（`.github/runner/guard.sh`）：以前 main 上的 `schedule` 一律拒绝，
dispatch 只放行 release-preflight、runtime、release、wasm-sdk；现在 main 上的 `schedule` 只放行 `perf`，
dispatch 也放行 `perf`。标签推送仍只放行 `release`，所以标签上只有托管系列。`tests/release/runner_policy.py`
加了对应的用例（只在 Linux 上期望放行：Windows runner 不跑性能矩阵，`guard.ps1` 不变）。改动要由主机管理员
重新安装到 runner 上才生效（`.github/runner/README.md`），在那之前自托管作业会被 hook 拒绝、失败，其余系列照常发布。

自托管 runner 同时跑别的项目的作业，结果比机器本身能给的更吵；harness 标出它看到的噪声。定时选在凌晨，
那时队列通常空。

## 5. 表格

`BENCHMARKS.md`：先是系列表（键、平台、CPU、runner 类型、轮数、最近一轮的时间、提交，链接到那次 CI 运行），
再是矩阵：每行一个用例（`workloads.CI` 的顺序，其它用例按名字排在后面），每列一个系列（Linux 在前、
WebAssembly 在后，托管在前），单元格 `**1.72×** 1.65–1.80 · n=7`；多数轮次被标 noisy 的加 `†`；
保留的轮次里有失败的写出失败次数，全失败的写 `fail (n)`。

`summary.svg`：一张纯文字的小表（代表用例 × 系列的中位数），不依赖字体以外的东西，能被 GitHub 的图片代理渲染；
CPU 名会转义。

## 6. 没覆盖的

- **macOS**：`bench.py` 只在 Linux 上跑；`tests/perf/darwin_*.py` 是另外几组专门的微基准（Darwin 元数据、IPC、
  Mach RPC），不是 native/vmia 比值套件。托管的 macOS runner 能跑 AArch64 worker，但需要先给 `bench.py`
  一个 Darwin 的 native 比较器和 worker 运行器。下一步。
- **Windows**：没有原生的基准路径，只有 wine 下的 `vmia-wine`（README 说它只作参考）。Windows runner 是
  Session 0 的服务，跑 engine-test 构建；要在那里量，需要一个 Windows 上的 harness。
- **真实负载 `app.*`**：需要 rootfs 和 root（见第 1 节）。自托管 runner 若有 `~/.cache/vmia-perf/rootfs`，
  也因为 rootless 而跳过。办法之一：把 rootfs 做成 pack（`--root FILE`），native 用 `unshare` 跑，以后再做。
- **AArch64 自托管**：项目没有 AArch64 Linux 机器（M1 Mac 不是 Linux）。
- 不做回归门禁：矩阵只记录；门禁仍是 check P（`bench.py gate`）。

## 7. 验证了什么，没验证什么

本地（4 核 x86-64 容器，与其它会话共用，负载 2–3）：`bench.py run --matrix ci --rootless --repeat 5
--wasm-node node` 一次跑完 native、`vmia-shadow`、`vmia-wasm` 三个配置，构建缓存是热的，共 2 分 35 秒；提交后在干净的树上再跑一次 1 分 21 秒；都没有失败。
它的 `results.json` 经 `matrix.py record` 分成两个系列，在一个临时 git 仓库里 `update`，生成了 `BENCHMARKS.md`、
`summary.svg`、`summary.json`。`test_matrix.py`（裁剪到 10 轮、表格、SVG 合法、转义、空分支）通过；
`perf.yml` 过 actionlint 1.7.9（带 shellcheck）；`runner_policy.py` 通过。

没验证的：

- `perf.yml` 没在 GitHub 上跑过：托管 runner 上的耗时、`publish` 第一次建分支和推送、并发重试，都只有第一次运行能说明。
- AArch64 系列：客户程序为 AArch64 建好并在 qemu-aarch64 下跑过（`micro`、`calls`），但 worker 在 qemu-user
  下不能运行，`bench.py` 在 AArch64 上的整条路径没跑过。
- 自托管：hook 需要重新安装；`schedule` 事件的 `GITHUB_ACTOR_ID`、`GITHUB_TRIGGERING_ACTOR` 按文档是最后修改
  cron 的人，经合并队列合入后是不是维护者，没有验证（若不是，hook 拒绝，作业失败，是安全的一侧；dispatch 不受影响）。
  该服务下能否建 zig 的缓存、`--rootless` 是否够用，也只有第一次运行能说明。
- 仓库设置是否允许工作流令牌写 `perf-data`（组织策略可能把令牌限为只读）：不允许时 `publish` 失败，工件里的轮次
  保留 14 天，可以手动 `matrix.py update --store CHECKOUT DIR` 后推送。

## 8. 同源五法：`bench.py run --matrix five`

要回答的问题：同一份 C 源码，按 vmia 能跑它的几种方式跑，各花多少时间，以同一台机器上为宿主编译、直接运行的
那一份为 1.0×。`tests/perf/five.c` 每个负载一个程序（编译时用 `-DFIVE_*` 选：wasm32 通道的 `_start` 不给
`main` 参数，所以不在运行时选），同一份源码、同一个 `-O2`，构建四次：

| 列（配置） | 含义 | 程序 |
| --- | --- | --- |
| 1. `native` | 基线 | `zig cc -target ARCH-linux-musl -static`，直接运行 |
| 2. `vmia-shadow` | vmia，原生宿主 | 同一个文件，`vmia run`（Linux worker） |
| 3. `vmia-wasm32` | vmia 原生 wasm32 通道（54-native-wasm-guest.md） | `vmia-cc` 构建，vmia.wasm 在 Node 里从 bench pack 运行 |
| 4. `wasi-node`、`wasmtime` | 纯 WebAssembly，没有 vmia | `zig cc -target wasm32-wasi`，Node 自带的 WASI（`wasi_run.mjs`）和 Wasmtime（`wasi_run.py`） |
| 5. `vmia-wasm` | vmia 的兼容路径 | 2 的那个 x86-64 ELF，vmia.wasm 的 IR 解释器在 Node 里跑（AArch64 宿主上用同源的 x86-64 构建） |

负载：`calls.c` 的 `fib`、`dispatch`、`interp`、`jcc`（`cpu.*` 用例的内核，原样 `#include`，规模调到本机原生
几百毫秒）；`zstd`：vendored 的 Zstandard 解码器（`runtime/third_party/zstd`，未改）把它自己的源码（0.9 MB，
level 19，`five_corpus.py` 用钉住版本的 `zstandard` 压出，各机器上是同一帧）解压 160 次；`zstd-fork`：同样
160 次分给 `fork()` 出的 4 个子进程，每个把最后一次的输出（0.9 MB）和校验和经管道写回父进程，父进程读完并
`waitpid` 每一个。WASI 没有 fork，这一格写"not possible (no fork)"——这正是要说明的那一点：和纯 WASM
同一个引擎、差不多的速度，但有 fork、管道、wait。sqlite 没有做：要让同一份 amalgamation 同时在 vmia 的
wasm32 libc 和 WASI 上编过（VFS、锁、mmap 都要配置开关），就不再是"同一份源码、同样的编译"，下载也要另钉；以后再说。

### 8.1 怎么量，哪里公平，哪里不公平

- **交错、同一 CPU**：六个配置轮流跑（harness 的交错），全钉在一个 CPU 上；`zstd-fork` 的 4 个子进程也在这个
  CPU 上排队，原生也一样。V8 的后台编译线程也挤在这个 CPU 上：Node 的三列一样吃亏。
- **两个数**：表一是程序内计时的那一遍（先跑 1/16 规模的一遍不计时，再计时跑满）：不含进程启动、不含模块
  编译，是稳态。V8 的 wasm 没有 OSR：只被调用一次、在一个长循环里跑完的函数，这一次一直停在 Liftoff；预热
  那一遍让它分层，计时那一遍调用的才是 TurboFan 的代码。Wasmtime 用 Cranelift 先编译整个模块，没有分层；
  vmia-shadow 在预热中翻译完。表二是同一次运行从 spawn 到退出：Node 的启动、编译 16 MB 的 vmia.wasm 和客户
  模块（3、5 列）、Python 的启动和 Cranelift 编译（wasmtime 列）都在里面。几百毫秒的负载上这部分占比大，
  表二不能读成稳态，只说明"一条命令跑完"要多久。
- **结果一致**：每种方式打印结果的校验和，和 native 不同就判失败（这一轮全部一致）。
- **不同之处**（同源不等于同代码）：wasm32 是 32 位指针；3 列链接 vmia 的 wasm32 libc（`runtime/guest/wasm32/libc.c`
  加纯 C 的 musl 对象），4 列链接 wasi-libc：malloc、memcpy 不同。calls.c 的内核不调 libc；zstd 调
  memcpy/memmove/memset——3 列原来是逐字节循环，本分支改成 `memory.copy`/`memory.fill`（见下）。3 列里
  能到达系统调用的函数会被流式插桩（unwind/rewind 状态机）；zstd 有 56 个函数中 11 个被改写。
- **Wasmtime**：用 PyPI 上 `wasmtime` 51.0.0 的 wheel（Wasmtime 自己发布的 C API 构建，`five-requirements.txt`
  钉版本和 SHA-256），不是 CLI：GitHub 的 release 下载在开发容器里不可达，PyPI 可达，CI 上也一样装。
  Python 只出现在表二的启动里。
- **AArch64**：2 列是 Linux AArch64 worker 跑 AArch64 ELF；5 列跑的是同源的 x86-64 构建，比值仍对 AArch64 native。

### 8.2 系列与表

`matrix.py record` 把一次 `--matrix five` 的结果记成一个系列 `five-ways-ARCH-CPU-KIND`，保留所有配置
（不是每个 vmia 配置一个系列：它们只和同一次运行里的 native 比）。`BENCHMARKS.md` 在矩阵之后给每个这样的
系列两张表（"Same source, five ways"：程序内计时、spawn 到退出），单元格是保留轮次比值的中位数和范围；
主矩阵、`summary.svg` 不受影响。`summary.json` 里这些系列多 `ways`、`exit`、`native_ms`，另有一个
`five_ways` 对象给主页（`website/build.py`）：x86-64 系列上 `five.zstd`（"zstd decode"）各方式的中位数比值，
键为 `native`、`vmia-elf`、`vmia-wasm32`、`wasmtime`、`vmia-x86-wasm`，没量到为 `null`。

CI：`perf.yml` 的 `five` 作业，托管 `ubuntu-24.04` 与 `ubuntu-24.04-arm`，`--repeat 5`，产物
`perf-round-five-*` 由 `publish` 一并发布。它额外安装 `five-requirements.txt`，没有 llvm-nm 时装 `llvm`
（wasm32 SDK 过滤 musl 对象要一个能读 WebAssembly 目标文件的 nm；GNU nm 读不了，见下）。

### 8.3 本机结果

4 核 Intel Xeon Processor @ 2.10GHz（共享容器，有其它会话在跑，负载 1–4），Node v22.23.5，Wasmtime 51.0.0，
zig 0.15.2；提交 `3e4c7583` 的树（量的时候它的哈希是 `6eef51b1`，之后只改了前一个提交的说明），`--rootless --repeat 7`，钉在 CPU 2，交错：

```sh
python3 -m pip install --target /tmp/py --require-hashes --no-deps -r tests/perf/five-requirements.txt
PYTHONPATH=/tmp/py ZIG=.../zig python3 tests/perf/bench.py run --matrix five --rootless --repeat 7 --out OUT
```

程序内计时（中位数比值；native 列为毫秒）：

| 负载 | 1. native | 2. vmia-shadow | 3. vmia-wasm32 | 4. wasi-node | 4. wasmtime | 5. vmia-wasm |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| fib | 147 ms | 1.35× | 1.96× | 1.95× | 1.62× | 14.8× |
| dispatch | 329 ms | 1.70× | 1.61× | 1.65× | 1.57× | 5.6× |
| interp | 319 ms | 1.32× | 0.61× | 0.60× | 0.80× | 10.3× |
| jcc | 322 ms | 0.88× | 1.68× | 1.79× | 1.36× | 4.1× |
| zstd | 149 ms | 1.01× | 2.17× | 1.65× | 1.43× | 20.0× |
| zstd-fork | 155 ms | 1.14× | 2.73× | 不可能（无 fork） | 不可能 | 20.1× |

spawn 到退出：fib 1.44 / 3.06 / 2.11 / 2.16 / 16.0；dispatch 1.76 / 2.15 / 1.73 / 1.85 / 6.4；interp 1.36 /
1.22 / 0.74 / 1.06 / 11.1；jcc 0.93 / 2.25 / 1.90 / 1.66 / 4.9；zstd 1.10 / 3.53 / 1.91 / 2.38 / 24.0；
zstd-fork 1.20 / 4.10 / — / — / 24.3（顺序同上表）。多数格的变异系数超过 5%，被标 noisy：这台机器同时有别的构建。

读法：四个 calls.c 内核上 3 列与同一 V8 里的纯 WASI（4 列 Node）相差在 ±6% 内，即通道本身几乎不加成本；
`interp` 在 V8 里比原生快（0.6×）。zstd 上 3 列仍比纯 WASI 慢约 1.3 倍：改 memcpy 之前是 2.61×（另一次同样的
运行），之后 2.17×；剩下的差距多半是插桩（热函数能到达 malloc 的系统调用，被改写）或 vmia libc 的其它部分，
没有再查。fork 加管道在 3 列比单进程多约 26%（2.73× 对 2.17×），在 2 列多约 13%（1.14× 对 1.01×）。

### 8.4 验证了什么，没验证什么

- 本机：两次完整运行（改 memcpy 前后），全部配置通过、校验和一致；`test_matrix.py` 覆盖 five-ways 的记录、
  保留 10 轮、表格和 `five_ways`；`perf.yml` 过 actionlint（带 shellcheck）。
- 没在 GitHub 上跑过：`five` 作业的耗时、ARM64 上整条路径（AArch64 worker、在 arm64 上构建 vmia.wasm 和
  SDK、arm64 wheel）都只有第一次运行能说明。
- 没测浏览器：headless Chromium 里跑 3、4、5 列需要一个能从 pack 运行指定程序、并读回输出的页面，没有做。
- macOS、Windows 不在这一组里（和矩阵一样，第 6 节）。
