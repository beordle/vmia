# Linux x86-64 worker 的稳定性扫荡（第一轮）

目标：用循环压力把影子引擎（Linux guest）里出现概率只有几个百分点的崩溃、挂起和结果错误找出来，逐个定位、按长期正确的设计修掉。背景是 `perf-jsc.md`"后续 TODO"的 C 节：前几轮性能工作顺带修了三个 2–20% 的竞争缺陷（`d70b7ff`、`78e8be1`、`b55e6fb`），说明还有没被发现的。本文对应 C1–C4。

## 方法

脚本是 `tests/stress/stress.py`：

```sh
python3 tests/stress/stress.py build OUT                       # worker、guest 程序、原生的校验值
python3 tests/stress/stress.py run OUT --condition idle,load,banks --count 25 --tag NAME
python3 tests/stress/stress.py report OUT --tag NAME           # 按用例和条件的表
```

用例（30 个）：

- `tests/linux`：smoke、smoke_pie（fork、vfork、线程、信号、futex、epoll 等全套）、spawn、`smoke vectors`、`jit` 的 churn（带 `ELFRUN_SHADOW_BANKS=6:65536`）、kicks、smc、relink、neighbour、forms、burst、dual。
- `tests/perf`：`mt` 的 cold、poly、recycle；`mtio` 的四个用例；`jit` 的 patch、patch-mt、emit、dual；`Mt.java`、`jsc_mt.js`、`node_mt.js`（宿主的 java、jsc、node，glibc 动态链接）。
- Go：`app.go-preempt`（GOMAXPROCS=2），`app.go-stress`（GOMAXPROCS 2 和 4）。

每次运行的判定：

| 判定 | 含义 |
| --- | --- |
| `signal X` | worker 或 guest 死于信号 |
| `hang` | 超时；这时先把进程组里每个线程的 `stat`、`syscall`、`wchan`、内核栈存进 `OUT/fail/`，再杀掉 |
| `exit N` | 退出码不对 |
| `wrong` | 缺了必需的输出行。Java、jsc、node 的 `check N` 必须和 `build` 时原生跑出的一致 |

三种条件：

| 条件 | 做法 |
| --- | --- |
| idle | 只跑被测程序 |
| load | 每个宿主 CPU 一个原生忙循环 |
| banks | `ELFRUN_SHADOW_BANKS` 调小：小程序 `3:65536`，大程序 `4:1048576`，逼代码空间不停退役和重用 |

load 条件下超时放宽到 idle 的 3 倍。

另外循环跑了整套 `tests/linux/run.sh`（shadow、shared 两部分并行），用来找 C2、C4。

机器：本容器，4 核共享，没有硬件计数器。两轮扫荡与二分、`run.sh` 循环有时同时进行，所以 idle 条件实际上并不完全空闲，记在这里。

## 结果

第一轮（修前的 worker，`bf1833a` 之前）：

| 条件 | 次数 | 失败 |
| --- | --- | --- |
| idle | 725（每个用例 25） | 1：`linux.jit-churn` SIGSEGV |
| load | 470（每个用例 16–17） | 3：都是 `linux.jit-churn` SIGSEGV |

第二轮（合并 main 后的 worker，`895c7fd`，含下面缺陷 1 的修复）：

| 条件 | 次数 | 失败 |
| --- | --- | --- |
| load | 448（每个用例 15–16） | 0 |

banks 条件两轮都没跑完就收尾了。jit-churn 自己就是小代码银行下的用例，单独跑过几百次（见缺陷 1）；`perf.mt.recycle` 也带小代码银行，都在上面的数字里。完整的 banks 扫荡留作下一轮。

`tests/linux/run.sh` 用合并后的 worker 跑了 7 轮。5 轮 330 项全过，另外 2 轮各有一次 `shadow-jit-neighbour` 超时（见"观察"）。

除 jit-churn 外，30 个用例在两种条件下都没有出现崩溃、挂起或校验值错误。

## 缺陷

### 1. 回收代码空间时把链接写进别的块（引擎，已修）

- **现象：** `jit churn` 在 `ELFRUN_SHADOW_BANKS=6:65536` 下约 9–13% 的运行以 SIGSEGV 结束，没有任何输出，也没有 core。worker 并没有自己崩溃：是 guest 收到 SIGSEGV、默认动作，由 `signals.c` 的 `default_action` 结束进程。
- **二分：** 以 `4dfbaea`（0/100）为好，`git bisect run` 每步跑 100 次，定位到 `eca7133`（锁外翻译），那个提交上是 38/100。
- **根因：** `continue_learning` 先走无锁的 `continue_unlocked`，后者一进来就把 `state->epoch` 改成当前 epoch。回收进行中（`recycling`）它查不到块，线程转走加锁路径。加锁路径用 `code_alive(state->epoch, patch_site)` 判断发起跳转的那段代码是否还在，可这时用的已经是新 epoch。于是一个已退役、清空并被重用的 bank 里的旧出口被判为存活，`link_block`（以及 `learn_site`）把 rel32 写进了现在占据那段地址的另一个块中间。
- **怎么查到的：** 现场在调试构建里取证：每线程事件环，加一个受引擎锁保护的全局"代码写入"环。现场是 getpid 的调用线程从自己的块经一个被这样写坏的出口，跳进了 spinner 线程的循环块，循环到 `stop` 后用自己的栈 `pop rbp; ret`，返回到 0。全局环里记录到了那次写入：位点属于已被重用的旧块，目标是 bank 2 起点的 spin 块，发生在退役之后的 epoch。
- **修复：** 入口一次取下分支代码运行时的 epoch，两条路径都用它。本分支的 `36fd0cf` 和 main 上另一会话的 `5f03d18` 修的是同一个缺陷，合并以 `5f03d18` 为准，因为它更完整：除此之外，退役时把紧接的那个 epoch 也记为可能跑过旧代码（`bank_retired_epoch = epoch + 1`），堵住经旧表项或单元格进入的路径。热路径没有变化。
- **概率：** 修前约 11%（150 次中 17 次；另一组 100 次中 9 次、13 次）；修后 0/300（`36fd0cf`）、0/100（合并后）；第二轮 load 下 0/16。

### 2. 会话快照认不出带版本号的宿主管道记录（core，已修，C3）

`core/snapshot/session_format.c` 拿 FILE 记录的 kind 字直接和 `KERNEL_SNAPSHOT_FILE_HOST_PIPE` 比较。可自从管道记录了容量和属主，`kernel_snapshot_put_host_pipe` 写出的就是带版本的 kind（`KERNEL_SNAPSHOT_KIND`）。结果有两个：会话里跨进程共享的管道被当成各成员私有的记录；改写出的那一端还丢了容量和属主，自己的读取方会拒绝它。

这影响 Windows worker 的会话快照（`host/win32/snapshot.c`）。现在拆开 id 和版本，按版本读，写回时保留成员存的全部字段。`test_snapshot` 的测试数据改为合法的端（访问模式与端一致、有容量）。提交 `7f0b70b`。

### 3. procfs 的 fdinfo 按路径 stat 是 0400，fstat 是 0444（core，已修，C3）

Linux 的 fdinfo 是 0444。三处共用一个常量 `FDINFO_MODE`。`shadow-proc-fdinfo` 原来每次都失败，现在通过。提交 `2253345`。

### 4. 测试本身的问题（C3）

- `test_scope`：procfs 的 `fd_path_ops`（`/proc/PID/fd` 链接或 socket inode 的 O_PATH 定位符）新加时没有登记豁免条目，补上（`f778172`）。
- `tests/linux/run.sh`：两处检查读了另一部分的文件，每次运行都打出 sed、grep 错误，现在先问 `selected`。`itimer-fork` 早已通过，从 `scope_expected_failures.txt` 去掉（`8a7909d`）。
- `shadow-escape`：在本容器基线就通过，没有复现失败。

## 观察（不是缺陷）

- **jit 用例在负载下慢得多，原生同样如此。** load 条件下 `jit smc` 平均 58–65 s（idle 6 s），neighbour、dual 也慢 10–70 倍。同样负载下原生 `jit smc` 要 15.7 s，neighbour 0.05–10 s，vmia 约为原生的 4 倍，和其它用例的比值一致。原因在测试本身：每轮靠空转的线程和主线程握手，CPU 被占满时每次握手都要等调度。
- **run.sh 里两次 `shadow-jit-neighbour` 超时就是这个原因。** 它在 run.sh 里只有 120 s 上限。负载下单独跑 8 次全部完成（2–95 s），扫荡里还有一次 143 s 正常完成，所以不是挂起。是否放宽这个上限留给 run.sh 的维护者决定。

## 未查清

- **C2：** `shadow-spawn` 在负载下偶发失败。扫荡里跑了 58 次（修前 idle 25、load 17，合并后 load 16），加上 run.sh 7 轮，0 失败，没有复现。
- **C4：** `smoke_pie-host` 偶发失败。负载下原生跑 30 次，加 run.sh 7 轮，0 失败，没有复现。原始失败没有留下日志，无从下手；下次出现时要保留 `smoke_pie-host.out`。
- **banks 条件的完整扫荡。**

## 下一轮建议

1. 跑完 banks 条件（每用例 20 次以上）。
2. spawn 和 smoke 用 `--jobs 4` 并发，加大进程创建的争用。
3. 把 stress.py 的 hang 现场（每线程内核栈）用于下一次 C2 失败。
