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
