# VMIA 统一跟踪与等待诊断

VMIA 在 macOS 和 Linux 上把实例内的跟踪事件写到同一个文件。客体卡死、控制连接断开或实例已退出时，宿主仍能直接查询。现有 `--trace`、`/proc/binder` 和 Darwin 专用崩溃报告都可独立使用。

## 快速上手

```sh
vmia run --record /tmp/boot.vmtrace --root "$ROOT" /bin/busybox sleep 60
vmia trace waits /tmp/boot.vmtrace
vmia trace timeline /tmp/boot.vmtrace --kind resource.limit --json
vmia trace waits /tmp/boot.vmtrace --chain 215 --json
vmia trace export /tmp/boot.vmtrace > run.perfetto.json
```

运行时可在另一个终端查询。示例中的 TID、事务号和 PID 需换成现场值。`--tx` 匹配 Binder 事务或其直接关联的父编号，节点编号与事务号不同。`--pid`、`--tid`、`--comm` 精确匹配，`--kind binder.` 按事件名前缀过滤。`--chain` 单独用于 waits，只有当前投递记录与接收线程身份同时匹配才沿边继续。历史接收者和普通 futex 等待只提供线索。

`run` 或 `restore` 时指定新的绝对路径。默认记录任务、等待、调度和 IPC，`--record-full` 增加逐次系统调用及 macOS HV 进出事件。`--record-tid N` 在采集端限制线程，可能缺少对端事件。建议首次排查保留所有线程。独立的 `vtrace_darwin --engine hv --record /tmp/mach.vmtrace -q /bin/echo hello` 也生成同一格式，单独计时。导出使用 Perfetto 可读的 Chrome Trace JSON，包含瞬时事件、耗时区间和 IPC 流。

## 实例为何退出

```sh
vmia trace timeline /tmp/boot.vmtrace --kind instance. --json
vmia trace export /tmp/boot.vmtrace --kind instance. > instance.perfetto.json
```

macOS 启动器、监督进程和 worker 使用同一个环形缓冲区和时钟。启动器和监督进程只写历史，不占用客体线程的等待槽。
启动器在 fork 前创建并映射录制文件，回收监督进程后才释放映射。文件改名后，事件仍写入原文件。
`observer_pid` 是写入事件的宿主进程，旧文件可能缺少该字段。
`supervisor_pid` 和 `member_pid` 是宿主 PID，`pid`、`tid` 为 0。指定 `--record-tid` 时不采集这些事件。
先按宿主 PID 找到目标进程，避免把一次 `exec` 的结束当成整个实例退出。

| 事件 | 含义 |
| --- | --- |
| `instance.member_start` | 监督进程已登记一个 worker。长时间运行后起点可能已被覆盖。 |
| `instance.member_exit` | 监督进程观察到的退出。正常退出时 `result` 是退出值，因信号退出时看 `host_signal`。 |
| `instance.stop` | `control` 为控制请求，`cleanup` 为启动器收尾，`interrupt` 为监督进程收到中断，`error` 为服务错误，`boot_end` 为启动成员结束。 |
| `instance.terminate` | 监督进程向进程组发出终止信号的结果。0 表示请求成功，负值是宿主 errno 的相反数。 |
| `instance.worker_end` | worker 观察到的退出路径。客体收尾为 `guest_end`，进入默认终止信号处理为 `guest_signal`，监督端关闭为 `supervisor_lost`，生命周期套接字异常为 `lifetime_error`。 |
| `instance.exit_detail` | macOS 为直接子进程报告的可选退出信息。原因有 `memory`、`code_signature`、`decrypt`，`unspecified` 表示没有具体提示。 |
| `instance.supervisor_exit` | 启动器用 `waitpid` 回收私有监督进程。目标是 `supervisor_pid`，`member_pid` 为 0。正常退出看 `result`，信号退出看 `host_signal`，`wait_error` 的 `result` 为负 errno。 |

先出现 `control`，随后终止进程组并收到信号 9 的退出状态，即使启动器返回 137，也可以是正常停机。
若先观察到 worker 因信号退出，随后才有 `cleanup`，应继续对照宿主日志。信号编号沿用宿主定义。
`sender_pid` 仅在宿主向监督进程报告信号发送者时有效，0 表示未知。子进程的等待状态本身不包含发送者。
macOS 独立监督进程还在子进程退出队列上注册 SIGTERM 和 SIGINT，主循环读取通知后执行原有的停止流程。
这条路径只知道信号编号。启用或关闭录制不影响停机行为。线程内服务不注册这两项。
若 `instance.supervisor_exit` 显示 `cause=signaled`、`host_signal=9`，说明监督进程因 SIGKILL 退出。
这条记录来自父进程，时间是观察到退出状态的时刻。即使没有 `instance.stop`，也能看到该状态。
独立 worker 在生命周期套接字上观察到监督端消失后记录 `supervisor_lost`，随即以 125 结束自身。
该事件与启动器回收监督进程的事件可能按任意顺序出现。确认 worker 实际结束要看宿主进程退出通知。
收到 SIGKILL 的进程本身无法记录收尾。若主 worker 先消失，应对照同一 `member_pid` 的 `instance.member_exit`
和 `instance.exit_detail`。后者来自宿主 kqueue，可能缺失，不能由 `unspecified` 推断发送者或排除内存压力。
例如客体主动返回 137 时可见 `guest_end` 和 `exited`，两者的 `result` 都为 137。客体向自己发送 SIGKILL 时，
worker 先记录 `guest_signal`，随后监督进程观察到 `signaled` 与信号 9。直接向宿主 worker 发送 SIGKILL 时，
通常只能看到后者。单凭缺失的 worker 事件无法证明是谁发出了信号。
若先有主 worker 因信号 9 退出，随后是 `cleanup` 和监督进程正常退出，则应检查主 worker 的终止原因。
启动器若同时被杀、未完成回收或历史已被覆盖，可能看不到该事件。没有私有监督进程的路径不产生该事件。
`tests/android/test_recording.py` 在 macOS 原生 HV 上验证事件顺序、过滤与导出。

## 调度延迟和 CPU 用量

```sh
vmia trace timeline /tmp/boot.vmtrace --kind sched.slice --tid 123 --json
vmia trace export /tmp/boot.vmtrace --kind sched.slice > /tmp/slices.json
python3 runtime/tools/trace_report.py "$(command -v vmia)" /tmp/boot.vmtrace --tid 123
```

提供 worker CPU 计数的 M:N 后端在时间片归还时写一条 `sched.slice`。普通记录模式即可。事件只写历史，不改变当前等待关系。导出到 Perfetto 时，区间覆盖此次调度，前面的排队区间仍看 `sched.run`。线程退出时最后一段 CPU 用量计入进程，但退出路径不保证有末片事件。

| 字段 | 读法 |
| --- | --- |
| `queue_ns` | 本次获得 worker 之前，在就绪队列中的时间。与相应 `sched.run` 的 duration_ns 表示同一区间，只算一次。 |
| `runnable` | 取走该任务后仍在就绪队列里的线程数。 |
| `duration_ns` | 从调度开始到本次返回的宿主单调时间。 |
| `cpu_ns` | 归属此线程的 worker CPU 时间，包括代办系统调用的开销。 |
| `off_cpu_ns` | 区间时长减去 CPU 用量，下限为零。包含宿主抢占、锁等待和同步阻塞，单独看这个差值无法确定抢占时间。 |
| `sync_ns` | 片内明确标记的同步阻塞区间。与 off_cpu_ns 可能重叠，不能直接相加。 |
| `outcome` | quantum 表示用完预算，service 表示需要交回调度器检查事件，kick 表示外部打断，yield 表示主动让出或归还借出的名额，park 和 hold 分别表示等待系统调用和安全点停止。 |

离线报告中的 `sched.cpu`、`sched.off_cpu`、`sched.queue`、`sched.sync` 提供样本数、总量、P50、P95 和最大值对应的原始事件。总量只覆盖留存的样本。比较短测试前核对 metadata 中的 overwritten、gaps、lost，长时间启动可用 `--record-tid` 缩小范围或分段保存，再按 session、source、seq 去重。

### 追踪唤醒来源、执行区间和映射开销

```sh
vmia trace timeline /tmp/boot.vmtrace --kind sched.wake --tid 123 --json
vmia trace timeline /tmp/boot.vmtrace --kind memory.map --json
python3 runtime/tools/trace_report.py "$(command -v vmia)" /tmp/boot.vmtrace --tid 123
```

- `sched.wake` 记录同一会话内首次置位 blocker 的已记录调度任务。目标是事件自身的 `identity`，来源是 `waker_identity` 和 `peer_pid/peer_tid`。`duration_ns` 从发布到目标进入就绪队列。该区间可能和停放区间重叠。中继、计时器、过滤掉的生产者和没有可靠来源的事件不填来源。要看两端，采集时不要限制单一 TID，查询时再过滤。
- 报告的 `scheduling` 汇总配对、迁移和已知生产者次数。`longest_queue` 展示排队最久的配对、前后 worker、就绪原因及可追溯的生产者。只关联同一线程身份、区间起点精确相符的就绪和运行事件。首次运行和缺失起点的样本归入 `initial_or_unmatched`。
- `wake_edges` 给出匹配次数最多的 20 对生产者和目标身份。HV 在定时器或外部中断让出时保存客体 PC。`interrupted_pcs` 按进程身份和地址汇总前 20 位，可用 `--elf` 标注。采样频率受时间片和外部打断影响。它只表示中断时的位置，不能当作指令执行次数。`sched.slice.syscalls` 统计该片新进入的调用，不重复计算停放后的重试。
- `--record-full` 模式下，支持计时的执行引擎额外记录 `sched.execution`。每个有引擎入口的非终止片汇总 `entries`、引擎墙钟 `engine_wall_ns`、引擎调用消耗的 worker CPU `engine_cpu_ns` 和片内其余 CPU `runtime_cpu_ns`。采样失败或差值不一致时两项 CPU 输出 null。引擎区间包含进出虚拟化的开销，不能据此推算纯客体指令时间。逐次采样有额外成本，性能基线应使用普通模式。
- `memory.map` 记录宿主按需映射调用。普通模式按片汇总，完整模式逐次写入。`mapping` 汇总 `map_calls`、成功的 `map_bytes`、调用墙钟 `map_ns`、成功的多页 `batches` 和 `failures`。重映射重复计数，不能用累计字节替代常驻内存。调用耗时不包含页表遍历和更新。

### 每个线程的系统调用：`--debug syscall-stats=SECONDS`

```sh
vmia run --debug syscall-stats=5 --root / /usr/bin/wine app.exe 2> calls.txt
grep vmia-syscalls calls.txt | sort -k9 -n -r | head
```

像 `strace -c`，但按线程、按时段：每个客体线程数自己的系统调用，按调用号记次数和墙钟时间（在调用里的时间，等待也算），每 SECONDS 秒打一行 `vmia-syscalls: pid P tid T in S s: N calls; NAME COUNT MS ...`（最多的 8 种），线程结束时把剩下的再打一行。计数在线程自己的 `KernelTask.syscall_stats` 里（第一次调用时分配），不加锁；没有调用的线程不打。每行一次写出，实例里的进程共用 stderr 也不会混行。停放的调用（`KERNEL_PARK`）在它重新运行到结束时才算一次，时间从重新运行算起，所以一次阻塞的 `read` 的等待落在它最后那次运行里。它借 `--trace` 的观察位（`KERNEL_WORK_TRACE`），开着时每次调用多两次时钟读。SECONDS 为 0 时只在线程结束时打。实例有共享的门铃时（Linux），行尾还有本进程门铃的三个计数：`doorbell rings R fan-outs F direct D`，即按响门铃的次数、中继线程扇出的次数、以及通知方直接叫醒睡眠者的次数（14-unix-sockets.md 7.1 节）。check L 的 `shadow-syscall-stats` 看它的一行。

用在 Bambu Connect 上（TODO.md 的 Bambu 条目，第五轮）：Wine 服务器一个线程每 5 秒四五十万次调用，Chrome 的 IO 线程每 5 秒五万次左右的服务器请求，每次的 `read` 平均等 80 到 120 µs。原生的对照用 `/proc/PID/task/TID/io` 的 `syscr`/`syscw`。

## 容量诊断

`resource.limit` 是内核分配失败时的瞬时事件。各分配器在判断失败时记录同一时刻的已用量 `used`、上限 `capacity`、本次请求 `requested`、单位 `unit` 和负错误码 `result`。三个量均按分配器实际计费口径统计。若总空闲量够但找不到连续区间，申请仍可能失败。按 `identity` 和 `call` 对应同一次系统调用，避免用接近的时间猜归属。该事件不改写当前等待，也不占用事务编号。

```sh
vmia trace timeline "$log" --kind resource.limit
vmia trace timeline "$log" --resource mount.namespaces --json
vmia trace timeline "$log" --resource binder.async --json
```

`--kind` 匹配事件名前缀，`--resource` 精确匹配资源名。已接入的槽位包括 `mount.namespaces`、`power.sources` 和 Binder 的 `nodes`、`refs`、`threads`、`events`、`deaths`、`transactions`。字节资源包括接收端映射 `binder.mapping`、单向事务配额 `binder.async`、实例存储池 `binder.arena`。其余分配器仍需逐个接入。若历史已覆盖，没有看到失败事件不能证明未发生过失败。

## 离线报告

在仓库根目录运行以下命令。报告只需 Python 3.9 以上的标准库和 VMIA 的读取器。录制文件名由用户指定，与客体系统和执行引擎无关。

~~~sh
vmia trace waits "$log" --json > waits.json
python3 runtime/tools/trace_report.py vmia "$log" --waits-json waits.json > report.json
python3 runtime/tools/trace_report.py vmia "$log" --pid 215 > process.json
~~~

- `counts` 和 `limits` 汇总历史事件和容量失败。先检查 `metadata` 中的覆盖、丢失和缺口，再解释数据。默认录制只保留涉及等待或关联事务的部分系统调用返回，分析所有调用或 HV 执行区间时要在启动时加 `--record-full`。
- `latency` 给出保留样本数、P50、P95 和最慢样本的原始事件坐标。报告用同一次录制中的 IPC 序号匹配发出与投递，按回复的父编号匹配 Binder 服务区间，服务耗时包含嵌套调用。按 PID 或 TID 筛选时，涉及该线程或进程的跨端区间保留两端。HV 区间只接受同一线程、同一分片相邻的进入和退出。缺少起点的结束事件计入 `missing_starts`。
- `waits` 默认为查询时刻的等待，`--chain TID` 只沿当前可确认的依赖查询。用 `--waits-json` 可回看同一会话的历史采样，报告会检查会话编号。等待快照与时间线分别采样，观察时间见 `wait_metadata` 和 `metadata`。
- `--elf PROCESS:BIAS:PATH` 可重复指定。PROCESS 是录制中的 `process` 身份，BIAS 是该映像的运行时加载偏移。例如 `--elf 42:0:/tmp/probe` 适用于身份 42 下未重定位的可执行文件。只解析小端 ELF64 的函数符号表，地址超出符号范围或符号缺失时保留原始 PC。请使用同一进程本次 exec 的文件和偏移。
- 可选的 `--anr PATH` 按 Android 转储的 PID 和系统线程号 sysTid 给等待记录附上栈帧。使用同时采集的转储，跨启动或线程号复用可能误配。报告不推断普通 futex 的持有者。

## Linux 接口事件

`memory.psi` 记录注册监控窗口的结果。object 是微秒窗口，code 是微秒阈值，flags 的低三位依次标识 full、打开时有 CAP_SYS_RESOURCE、使用 5.10 窗口规则。`memory.oom_adj` 记录目标和分数变更，按有符号 32 位数读 code。`power.acquire`、`power.release` 和 `power.stats` 记录唤醒源操作和统计读取。容量失败共用 `resource.limit`，不用从调用返回码猜分配器。

## 先定义要回答的问题

以 system_server 的一次同步 Binder 调用为例。客户端提交了什么请求，服务端什么时候取走，哪一个线程在处理，回复是否已经到达，客户端何时恢复执行？如果服务端又阻塞了，沿着它的等待对象继续查。把总耗时分成排队、服务、回复后等待执行等区间，保留各段的原始事件编号。嵌套调用需要区分自身时间和包含子调用的时间。

一次采集需要两种互补的数据。

- **当前状态**。每个线程保留当前调用、进入时间、最近一次进展、调度状态、等待对象、截止时间和已知对端。即使等待已经持续一分钟、开始事件已被覆盖，也能看到它还在等。按线程发布一致的记录，跨线程读取标出采集时间范围，避免把不同时刻看到的依赖断言为死锁。
- **事件历史**。记录发生过的状态迁移及其关联。门铃已响、等待条件发生变化、进入就绪队列、调度器选中线程、开始执行客体代码是不同的事实。缺少证据的区间显示未知。看到一次通知无法证明哪个线程取到了工作。

例如下面是同一笔同步事务的假设时间线，时间相对提交时刻，数值仅用于说明查询应当返回什么。

| 时间 | 证据 | 可以下的结论 |
| --- | --- | --- |
| 0 ms | A 提交事务，目标是进程 B | 请求在 B 的队列中，尚无接收线程 |
| 4 ms | B 的线程 T 取走请求 | 排队 4 ms，处理线程已知 |
| 9 ms | T 提交回复 | 从投递到回复 5 ms，可能包含 T 自己的等待 |
| 10 ms | A 的等待条件满足，调度器将 A 放入就绪队列 | A 已就绪 |
| 85 ms | 调度器选中 A，随后 A 读到对应回复 | 75 ms 花在就绪队列，应先检查调度和执行名额 |

若只看见 9 ms 的回复和 85 ms 的读取，中间 76 ms 只能标为待解释。若 A 在 10 ms 因信号就绪、重试后再次阻塞，时间线须展示两次等待。定位到 A 的具体线程后，只有客体栈或相应运行时的证据才能进一步判断它持有哪些 Java 锁。

## 复用边界

| 现有入口 | 复用的部分 | 仍由原组件负责的语义 |
| --- | --- | --- |
| [任务观察层](33-task-observe.md) 与 `core/syscall.c` | Linux 每线程工作字和冷路径，按需开启 | seccomp、ptrace 和 perf 的执行顺序与客体 ABI |
| [调度器](36-scheduler.md) 与 `host/darwin/hv_aarch64.c` | 等待、就绪、运行、让出执行名额，以及 HV 重新进入客体的边界 | 引擎私有调用、线程模型和 vCPU 细节 |
| [Binder](43-android-devices.md) | 事务序号、节点、通知、活跃事务和两端线程 | Binder 协议、计数及现有 `/proc/binder` 输出 |
| `host/darwin/fixed_native.c` 与 `darwin_trace.c` | 阻塞快照、关联对端、崩溃聚合和展示方式 | Mach 消息、端口、workqueue 和 dyld 符号化 |
| [vtrace_darwin](40-vdebug.md) | 使用相同文件格式、独立会话和时间基准 | 独立运行 Mach-O 程序和文件审计 |
| [perf](perf-events.md) | 共享采集位置，按需导出已有数据 | 客体控制的事件、过滤、继承、样本格式和丢失报告 |

统一的是事件头、对象身份、时间和查询。保留带类型的载荷，例如 Binder 的事务和引用、Mach 的消息与接收权、futex 的等待键。日志、等待图和时间线从相同记录生成。现有命令与客体接口继续兼容。

## 身份与因果

- 以会话号和进程表分配的 `identity` 区分同名线程和复用的 PID/TID。无进程表身份时使用会话内独立编号。恢复时新建文件和会话。头部保存单调时钟与实时时钟的锚点，时间字段以纳秒计。分片内用 `source` 和 `seq` 定位，跨分片按时间展示。时间接近本身无法证明因果关系。
- 系统调用以线程身份和 `call` 关联。`KERNEL_PARK` 重入分发产生 `sys.retry`，每次阻塞另有 `wait` 编号。依次查看 `sched.block`、`sched.park`、`sched.ready`、`sched.run`、`hv.enter` 可以区分阻塞、排队和再次执行。历史中的 `sched.ready.duration_ns` 从停放或挂起算到就绪，`sched.run.duration_ns` 从就绪算到实际分派。实时 `waits` 对就绪线程只显示当前排队时间。同步 FUSE 等待期间的执行名额出借另记为 `sched.lend`。
- Binder 保存请求、投递、回复、释放、引用、通知排队和读取。同步请求被接收后单独保留投递关系，直到事务结束。单向事务不建立等待回复的边。`flags` 中 1 表示单向，2 表示回复，4 表示系统调用中断。Mach 的发送、路由、实际接收以及 workqueue 分派单独记录。唤醒 futex 的线程不一定是持锁者。

## 文件和一致性

[记录格式](../core/instance/record.h) 为小端 VMTRACE1。宿主以 0600 排他创建约 25 MiB 的文件，worker 共享映射。采集时不复制 Parcel 或文件内容，记录可能包含线程名、客体 PC 和地址。跨机器分享前应检查。关闭时不创建映射。

[写入端](../core/instance/record_ring.h) 按线程身份分成 64 个环，每个环 2048 条。写入先占槽，提交时发布偶数版本。另有 8192 个状态槽及 4096 个 Binder 投递槽，历史覆盖后仍可查询长时间等待。[读取端](../cli/trace.c) 校验版本和大小，两次读取一致的已提交槽才参与查询。跨线程状态没有全局原子性，强制终止后可能留下最后一次发布的状态。`observed_ns` 取查询可见的最近记录时间，等待时长以它为上界时刻。

`overwritten` 统计超出历史容量的预留次数，`lost` 统计未能发布的事件，`gaps` 表示本次读取遇到的缺口，`missing_states` 表示缺失或不稳定的状态。各项可能重叠。全量采集会加快覆盖，长启动过程应及时导出关键时间段。事件缺失时不能推断从未唤醒。

## 回归与边界

- [核心测试](../../tests/core/test_record.c) 检查调用重入、状态生命周期和环回绕。[通道测试](../../tests/core/test_channel.c) 检查 Mach 消息因优先级改变接收顺序时仍可关联原始序号。[macOS 原生 HV 集成测试](../../tests/android/test_recording.py) 检查 Binder 请求与通知、延迟回复、实时等待链、并发 exec、futex、过滤和导出。运行 `python3 tests/android/test_recording.py BUILD_DIR/vmia`。
- [ReDroid 10 启动验证](43-android-devices.md) 分别使用 off、waits 和 full。读取两次客体属性，复查 system_server 和 Watchdog。
- 采集配置在启动时确定。Windows 尚无写入端。通用查询保留原始 PC，可按给定加载偏移解析 ELF64 函数，尚未实现自动映射重建、Java 锁归属推断或自动死锁判定。Darwin 专用符号化保留原入口。
- 本次运行验证使用 Apple Silicon 原生 HV，覆盖 Linux ELF、ReDroid 10 和独立 vtrace_darwin 执行 Mach-O。Linux 宿主仅交叉编译 AArch64，未运行原生 Linux 对照、Windows、完整 Darwin 客体或其 workqueue 端到端测试。

### 虚拟地址查询与锁开销

用 `vmia trace timeline boot.vmtrace --kind memory.vma --json` 过滤单次调度内的汇总，也可用 `trace_report.py` 查看 `vma` 分组。按 PID 或 TID 比较时要使用同一段工作负载。事件复用原有定长记录，不输出映射地址。它们不归属某一个系统调用。

- `access` 统计客体内存可访问性检查，`lookup` 统计按地址查区域。用 `probes / calls` 计算平均检查区域数。栈直接命中时可以为零。这两组的 `conflicts` 表示没有找到符合条件的区域。
- `hint` 统计有效提示页的空洞检查，`search` 统计从高到低的选址。`probes` 统计检查的索引节点、区域和独立栈。`conflicts` 分别统计提示被占用，以及检查时发现不合适的候选或与保留区间相撞的次数。剪枝跳过的子树不逐项计数。`peak_regions` 是该组观测到的最大区域数。
- `gap_update` 统计空洞树更新次数。`recomputed` 统计重算子树最大值的次数，包括拆分、旋转、连接与边界修复。同一节点可能计入多次。`rebuilds` 统计首次建树和整棵替换。
- `file_ref` 统计可识别的私有文件复用查询，只有提供 `file_keep` 等操作的宿主路径才会产生。`object_ref` 统计按对象号和代数查询地址空间持有的区域。`probes` 统计检查过的散列表槽位，回退时为区域数。`object_key` 统计实例内按稳定键查对象的次数，`probes` 统计检查的桶内记录，`peak_slots` 是对象表曾用槽位的高水位。三者的 `conflicts` 都表示查询未命中。计数不包括扩容、删除和维护索引的耗时。
- `region_edit` 统计成功提交的区域修改。`region_bytes` 按合并前写入暂存区和合并后写入新节点的区域条目累计字节数。`index_bytes` 只统计批量复制的旧索引字节，原地重连为零。两者都不代表总内存流量或分配器开销。对固定大小的局部修改，比较不同区域规模下的 `(region_bytes + index_bytes) / calls`，同时检查 `gap_update` 的重算量和全树重建次数。
- `--record-full` 还统计内核锁层的 `read_lock`、`write_lock`。用 `acquire_ns / calls` 看平均获取耗时，包括无竞争路径和宿主抢占。不能只凭它推断持锁时间或竞争次数。

统计范围限于调度器执行的已记录任务。未采集的路径和被环形缓冲区覆盖的事件不计入总数。检查元数据后再比较不同运行。

[`hv_vma.c`](../../tests/elf-runtime/fixtures/hv_vma.c) 可用同一客体程序比较不同版本。以下命令在 Apple Silicon 上用原生 HV 运行。末尾参数 `gaps` 每隔一页留一个单页空洞，改为 `dense` 则保留映射并交替修改各页权限。两种模式都反复申请两个连续页再释放，提示地址按固定顺序遍历。改为 `shared` 则保留同一 memfd 的一处映射，循环创建和解除别名映射，逐轮检查共享内容。可用 `object_key`、`object_ref` 核对平均查找量。省略模式则测试管道读写。

```sh
out=$(mktemp -d)
mkdir "$out/root"
zig cc -target aarch64-linux-musl -static -O2 -UNDEBUG tests/elf-runtime/fixtures/hv_vma.c -o "$out/root/vma"
vmia run --engine hv --debug aarch64-4k --root "$out/root:ro" --record "$out/run.vmtrace" /vma 4096 1024 gaps
vmia trace timeline "$out/run.vmtrace" --kind memory.vma --json
```

先核对跟踪没有丢失或环回覆盖，再分别累加同一操作的 `probes` 和 `calls` 求比值。跟踪包含准备和清理阶段。比较线程 CPU 时间时去掉 `--record` 和文件名，交替运行两个版本，取多轮 `cpu_ns` 中位数。客体计时只覆盖请求与释放循环，包含循环中的索引维护。
