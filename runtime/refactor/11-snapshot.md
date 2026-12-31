# 快照和恢复

目的：把一个运行中的 guest 进程写成一个与宿主无关的文件，之后在同一台或另一台机器上的新 worker 里从停下的地方继续运行。guest 看不出自己被停过：寄存器、内存、打开的文件、信号状态、pid 和 tid、单调时钟都接得上。

代码：`core/snapshot.{h,c}`（流格式、保存和恢复的全部逻辑）、`core/clock.{h,c}`（guest 时钟）、`core/task/sys_signal.c` 的 `kernel_signal_stop_others`（与 `execve` 共用的停线程原语）和它之上的 `kernel_signal_freeze`、`kernel_signal_park`、`kernel_signal_thaw`（冻结）、`abi/*/signal_frame.c` 的 `context_encode`/`context_decode`（寄存器记录）、各文件对象的 `KernelFileOps.snapshot` 和各文件系统的 `KernelFsOps.snapshot`，`core/snapshot/snapshot.c` 的 `kernel_snapshot_take`/`kernel_snapshot_resume`（冻结、按顺序列出线程、写快照，两个 worker 共用），以及各 worker 里只管宿主原语的接线：Linux worker（`linux/worker.c` 的"Snapshots"一节）、Windows x64 影子 worker（`windows/worker.c` 的"Snapshots"一节、`windows/control.{h,c}` 的控制管道、`windows/host_file.c` 和 `windows/host_pipe.c` 的宿主文件种类）。线程寄存器在两个 worker 上都由 `x86_shadow_thread_restore`（`engine/shadow/x86_64.h`）装回，CPU 模型和指令集由 core 按 `KernelSnapshotRestore.translator`（`x86_isa_translator`）检查，再由 `x86_insn_policy_set_cpu` 装上。测试：`tests/core/test_snapshot.c`（流、节的版本、嵌套记录）、`tests/core/test_snapshot_process_table.c`（进程表一节：第 1 版往返，第 0 版的两种布局升级）、`tests/core/test_process_table.c`（进程表）、`tests/snapshot-compat`（旧格式拒绝测试，check_build 的 R）、`tests/linux/run.sh` 的快照部分（端到端，`tests/linux/snapshot.c`）、`tests/migrate/run.sh`（Linux 和 Wine 下的 Windows 之间双向迁移，check_build 的 M）、`tests/windows/test_thread_stop.c`（Windows 线程的冻结和放行）。

## 会话快照模型

整会话快照由一个 `Instance` 发起。已有进程表负责 guest PID/TID 和父子关系。目录记录本轮的进程和线程、每个进程的地址空间、FD 槽和 CPU 契约，以及会话共享的对象。先冻结成员变更的提交边界，再确认本轮参与者。线程逐个报告停点和恢复就绪，worker 逐个报告捕获完成。

| 所属层级 | 持久状态 |
| --- | --- |
| 会话 | 成员目录、进程表、共享对象、根文件系统身份和时钟契约。已退出而未回收的进程保留退出记录。 |
| 进程 | guest PID、FD 槽、映射及该进程向 guest 公布的 ISA。FD 槽存自己的标志并引用打开描述。 |
| 线程 | guest TID、架构寄存器、TLS、信号和等待。未完成的等待保存对象、条件、期限和顺序。已完成而未返回的操作保存结果和必要的写回。 |
| 打开描述 | 状态标志、共享偏移和底层对象引用。父子继承和 `dup` 引用同一描述，独立 `open` 各有描述。 |
| 对象 | 管道队列、共享内存 backing 或外部文件引用。每个对象在会话内有记录 ID。普通文件的路径用于定位，同宿主重新绑定时校验文件身份。 |

恢复先校验元数据、引用、CPU 和映射约束，再建立未放行的目标实例。共享对象只建立一次，各 worker 通过现有执行入口导入映射、FD 和寄存器。等待在对象锁下重建，目标线程全体就绪后一起运行。宿主句柄、翻译缓存和等待队列节点由后端重建。私有页可以在放行后按需读取。

保存区分捕获完成、文件发布和源 worker 退出。发布失败时解冻原会话。替换模式先发布文件，再授权源 worker 退出。发布后如果退出授权的回复丢失，保留文件并报告交接未确认。自动恢复只能在源会话退出得到确认后放行。

**成员是冻结之后的进程。** 拍摄的进程先冻结自己，再列进程表里活着的进程（POSIX：`worker/linux_x86_64.c` 和 `host/darwin/snapshot_gate.c` 的 `take`，`posix_snapshot_collect_live_pids`）：它冻结前 fork 的子进程此时已在表里（`kernel_ptable_add_child` 在它的 `fork` 里，线程停下之前），而冻结之后它不再 fork。只有它一个时按单进程快照写；不止一个时由 `posix_snapshot_leader_prepare` 冻结其余成员，全体冻结后再列一次，补上这期间由其他成员 fork 出的进程，直到不再变。原先先列后冻结：列表取在 shell 的一个子进程退出之后、下一个 fork 之前，冻结前那个子进程出现了，于是按单进程拍摄，被 core 的 `check_process_table` 以 "the instance has another process" 拒绝，而整会话快照本来拍得成（macOS 26 Intel 上 `tests/release/macos_cross.sh` 的 `snapshot_here`，偶发）。Windows x64 仍先列后冻结（`host/win32/snapshot.c`），只有一个进程时冻结后再核对一次；核对出成员变了就放行、重列，最多 8 次，而不是拒绝。测试：`tests/linux/run.sh` 的 `snapshot-fork-before-freeze`：`--debug snapshot-hold` 让拍摄在冻结之前在 stderr 说一声并等实例里出现另一个进程（`posix_snapshot_debug_hold`，最多 10 秒），测试这时让 guest fork，快照必须是两个进程的会话并恢复出两个。没有验证的：macOS 和 Windows 上的这一改动只编译过；`vmia exec` 从外面在冻结之后加进来的进程仍被拒绝。

**空闲的实例不醒。** 每个进程有一个服务快照的 peer 线程（`posix_snapshot_peer_serve`），平时只等协调者的 epoch 变化。它原先和拍摄者的各步一样用 `coord_wait_step`，后者每 10 ms 醒一次（"prevents any lost cross-process wakeup"）：先看状态、再挂上等待队列和 arm，两者之间的通知会丢，所以要靠定时醒来补。拍摄者那几步还要查宿主的状态（宿主进程没了、`collect_member_ends`），时间片对它们是对的；peer 线程的空闲等待不是：它让每个进程每秒醒约 100 次，永远如此。ReDroid 开机后静止的 10 秒里，实例的线程切换 84209 次、CPU 0.97 秒，其中 init 和各 zygote 子进程（`main`）的 peer 线程占了九成。现在空闲等待是 `idle_wait`，按 core/event/wake.h 的协议：先挂上队列、arm，再看 epoch，没变才睡，不设期限；拍摄者改 epoch 之后才 `coord_ring`，所以要么 arm 在先、通知到达，要么查看在后、看到新 epoch。同样 10 秒降到 1915 次、0.18 秒（剩下的是 guest 自己的：composer 的 vsync、AlarmManager）。测试：`tests/linux/idle_quiet.sh`（L 的 `shadow-idle-quiet`）让四个 guest 进程睡着，数实例所有宿主进程两秒内的切换：之前 603 次，之后 0 次，上限 100。没有验证的：macOS 的 peer 线程（`host/darwin/snapshot_gate.c`）走同一函数，只编译过。

**正在退出的成员等它成为僵尸。** 列出的成员里可能有一个正走在退出途中：唯一的线程已离开（`kernel_ptable_remove_thread` 记下 `leader_exited`）、已开始退出（`exiting`）、信号已判它死（`fatal_signal`），或宿主进程已没了而进程表还没听说（Linux worker 正常退出时 `_exit`，进程表要等父 worker 的收割线程 `kernel_instance_process_gone` 才把它变成僵尸；macOS 上 broker 收割之前 sysctl 已报 `SZOMB`）。它既不会再冻结，也还不是快照会存的僵尸记录。原先 `posix_snapshot_leader_prepare` 把它当作已结束（`SNAPSHOT_MEMBER_DONE`）去掉：只剩拍摄者时按单进程拍，`check_process_table` 看到那条还不是僵尸的记录，以 "the instance has another process (pid N)" 拒绝——macOS 15 上 `tests/release/macos_cross.sh` 的 AArch64 快照连续两次就是这样失败的（busybox sh 循环里 `sleep` 子进程不断退出）。现在这是一段有限的过渡，不是失败也不丢东西：core 的 `kernel_ptable_ending` 说一个进程是活着、正在结束还是已落定（没有记录或已是僵尸）；主线程已离开而别的线程还在跑的进程算活着。拍摄者对还没冻结的成员问它：正在结束的标为 `SNAPSHOT_MEMBER_ENDING`（它的 peer 线程见此、或自己查到正在结束，就不参加冻结），落定后改为 `DONE`；参加了冻结（`FREEZING`）而进程随后没了的也改为 `DONE`。等待用协调者的 wake，并同时等 `Instance.task_exits`（`kernel_process_exit` 和 `kernel_instance_process_gone` 都会通知它），不是按时间睡；仍在原有的 10 秒期限内。宿主进程结束后由谁把它变成僵尸，各宿主不同：Linux worker 的收割线程（`host/linux/process_table.c`），macOS 上父进程 worker 的 relay（`darwin_guest_service_children` 里的 `darwin_instance_shared_import`）；而冻结在每个成员里都让 relay 停下（`quiesce_relays`，`take` 和 `darwin_peer_before_freeze`），父进程本身又是成员，于是 macOS 上冻结期间结束的成员永远等不到僵尸，停在结束赶上它时的状态（`ENDING`，或它的 peer 线程已开始冻结它时的 `FREEZING`），直到 10 秒期限（macOS 15 上的 `stuck: 11(st=5)`，90-known-defects.md）。所以拍摄者在等待的每一步、已冻结的 peer 在等 `CAPTURING` 的每一步，只要有一个是它子进程的成员既没冻结也没落定，就自己把子进程的结束收进进程表（`collect_member_ends` 调 core 的 `kernel_ptable_collect`，即进程表宿主的 `collect`，wait 在查看之前也这样做）。测试 `snapshot-member-exiting-held` 用 `--debug snapshot-hold-ends` 让 Linux 的收割线程在快照进行期间等着，和 macOS 的 relay 一样：修复之前以 `stuck: 2(st=6)` 超时，修复之后通过。成员都落定后若只剩拍摄者就按单进程拍，僵尸作为记录留在进程表里，恢复后父进程的 `wait4` 照样收到它的状态。Windows（`host/win32/snapshot.c` 的 `settle_members`）在列成员之前等到没有正在结束的进程（`exit_process` 的 `kernel_ptable_begin_exit` 之后、broker 看到宿主进程结束之前），否则那个成员永不冻结、等到超时；它和 `wait_member` 一样反复查看，最多 15 秒。测试：`tests/linux/run.sh` 的 `snapshot-member-exiting`：`--debug snapshot-exit-hold` 让结束的进程在唯一线程离开之后、宿主进程退出之前在 stderr 说一声，并等到一次快照列出它且拍摄者对它作了决定（`posix_snapshot_debug_exit_hold`，最多 10 秒，Linux worker）；guest 的子进程以 `SYS_exit`（不是 `exit_group`）结束，父进程等它。修复之前这个测试正以上面那句拒绝失败，修复之后快照是单进程加子进程的僵尸，恢复后父进程打印 "child 7"。没有验证的：macOS 和 Windows 上只编译过；冻结期间收子进程结束的这一步在 macOS 上没有运行过，peer 线程已开始冻结时进程结束（`FREEZING`）在 Linux 上也没有造出来；macOS 的失败按代码推断是上面第一条路径（`SZOMB` 或 `leader_exited`），没在 macOS 上重现；主线程已离开、其他线程还在跑的进程现在会被冻结并拍下而不是被悄悄去掉，这种进程的拍摄与恢复没有测试。

共享 `VMIASNAP` 流使用版本 2。[共享格式](../core/snapshot/session_format.c)在整组镜像中先写对象目录，再写成员。目录存打开描述、管道队列和 tmpfs backing。FD 槽继续引用进程内的打开描述编号，打开描述通过目录编号跨进程共享。管道两端保留各自的打开状态，引用同一个队列对象，排队字节只装入一次。首个成员按目录记录恢复 tmpfs，其他成员的共享映射按挂载名和 inode 找回 backing。临时保留的无名 inode 等全组准备好后再释放。进程表只保存一次。宿主句柄由恢复端重新创建或复制。旧流 reader 已移除，测试用合成的版本头验证旧镜像被拒绝。

Windows x64 的恢复启动器从同一 broker 启动所有成员。每个 worker 通过正常入口准备寄存器、地址空间和 FD，然后等待同一个放行信号。按路径打开的文件由 core 检查文件类型、设备和 inode。即使文件内容相同，替换文件也会导致恢复在放行前失败。旧 worker 等待镜像发布成功后才退出。当前整组路径覆盖同宿主 Windows x64，跨进程共享匿名映射仅支持已有 tmpfs backing 的情况。详细验收见 [同宿主 CrossOver 回归](../../tests/elf-runtime/README.md#快照功能基线)。

## 用法

```sh
ELFRUN_CPU=x86-64-v3 ELFRUN_CONTROL=/run/app.ctl elfrun-linux ./app &
echo "snapshot /var/app.snap" > /run/app.ctl        # 进程继续运行
echo "snapshot-exit /var/app.snap" > /run/app.ctl   # 写完后进程以状态 0 结束
elfrun-linux --restore /var/app.snap                  # 在新的 worker 里继续
```

- `ELFRUN_CONTROL` 指定一个 FIFO（不存在时 worker 创建），worker 的控制线程按行读取命令。快照先写到 `FILE.partial`，`fsync` 后改名为 `FILE`，所以看到 `FILE` 就说明快照已经完整。
- 拍不了快照时（见"拒绝"），stderr 给出 `elfrun-linux: no snapshot: 原因`，进程照常运行。
- 恢复时，标准流、根目录（`ELFRUN_ROOT`）和宿主 CPU 用新 worker 自己的；其余全部来自快照。恢复后的进程同样接受 `ELFRUN_CONTROL`，可以再拍。`ELFRUN_SNAPSHOT_REMAP=/,/data` 列出的挂载点不检查种类和身份，直接用新 worker 在那里挂的文件系统（见"跨主机迁移"）。

Windows x64 worker（`elfrun.exe`）：

```bat
elfrun run --cpu=x86-64-v2 --control app --mount /=C:\vm\root C:\vm\root\app
elfrun control app snapshot C:\vm\app.snap         & rem 进程继续运行
elfrun control app snapshot-exit C:\vm\app.snap    & rem 写完后进程以状态 0 结束
elfrun run --mount /=C:\vm\root --restore C:\vm\app.snap
```

- `--control NAME` 让启动器建立本机命名管道。Worker 一次服务一个客户端。客户端接收镜像，写入同目录的临时文件，同步后发布为 `FILE`。对于 `snapshot-exit`，客户端发布成功后才发送退出授权。发布失败或授权前断开时，worker 解冻源进程。客户端用退出码 1 报告捕获拒绝，用 125 报告传输、发布或授权确认失败。
- `--restore FILE` 代替 ELF 程序；参数、环境变量和程序都在快照里。`--remap /GUEST`（可重复）同 `ELFRUN_SNAPSHOT_REMAP`。

### Windows 的 ELF 映像与 fork

Windows 加载器按进程维护 `WindowsImage.mapped`。首次映射分配 8 项，容量不足时按需翻倍，先检查分配大小，再映射 ELF，映射成功后才增加计数。进程替换程序或释放映像时一并释放表和各项的 ELF 解析结果。

- Windows 跨进程 fork 的私有快照把映像放在独立的变长 `PART_IMAGES` 中。每条记录只含 guest 基址、ELF 最低地址和长度。子进程按节长度校验记录边界，分配自己的表。没有映像时该节长度为零。
- 进程内 fork 由 `mm_fork_copy` 复制内存。可报告分配失败的 `thread_fork` 钩子复制映像范围，页仍由子进程的地址空间管理。两种 fork 都不共享父进程的宿主指针或解析结果。
- `vmia snapshot` 的可移植文件格式保持不变。恢复时已有代码页由内存映射记录重建，加载器从空表开始登记新映像。即使恢复后立即 fork，也能传递空表。

`check_build.sh --only S` 的 `dlopen many` 检查在 fork 前加载 160 份库，子进程再加载一份并调用原有代码。Windows x64 实机还验证了两种 fork，以及加载 160 份库后保存和恢复文件快照、调用旧代码、fork 并在父子进程继续加载。Windows ARM64 仅交叉编译，未实机验证。

## 格式 1

下文是早期存储布局草案。当前流实现与旧版本的拒绝规则见 [会话快照模型](#会话快照模型)。

**状态：设计，尚未实现。** 今天的代码写的仍是旧的流（`"VMIASNAP"`、u32 格式号、一串 `{u32 type, u32 flags, u64 length, payload}` 节、END 节），本文其他各节里的 REGION、PAGES、FILE 等名字指的也是它。旧流的所有版本都只用于测试，从未公开；格式 1 从头设计，旧流的读者和旧的黄金快照一起删掉（见"迁移到格式 1"）。旧流的魔数相同，它的第 8–15 字节（u32 1、u32 0）在格式 1 里读作主版本 1、次版本 0、前言长度 0，前言长度小于 128 就拒绝，所以格式 1 的读者遇到旧流时明确地说："a snapshot of the stream format that came before format 1: this worker does not read it"。

**要求。** 快照要放进对象存储（腾讯云 COS、S3 及其他支持 HTTP 范围读和分段上传的存储）并从那里恢复。恢复的一方可能先只取对象的开头，所以开头必须自己说明一切：带版本的前言，给出目录的位置；目录给出每一节的位置、长度和哈希；之后只取需要的部分。"记录在末尾增长"只是记录内部的规则，不是布局的规则。

流里仍然没有宿主指针、句柄或宿主路径（也没有对象存储的地址），所有数字都是小端序。

### 布局

```
偏移 0
┌─────────────────────────────────────┐
│ 前言（128 字节）                     │ magic、主版本.次版本、前言长度、特性位、总长、
│                                     │ 目录的位置/长度/条数/条目大小、头部长度、校验和
├─────────────────────────────────────┤ 128
│ 节目录（条数 × 80 字节）             │ 每节：类型、版本、编码、标志、偏移、存储长度、
│                                     │ 原长、SHA-256
├─────────────────────────────────────┤ 前言和目录一定在前 64 KiB 以内
│ 元数据节（都很小，连在一起）          │ HEADER CLOCK PROCESS PROCESS_TABLE THREADS REGIONS
│                                     │ MOUNTS TMPFS FILES DESCRIPTORS DNS_MAP PREFETCH
├─────────────────────────────────────┤
│ CHUNKS：块索引（块数 × 64 字节）      │ 每块：空间、起点、长度、存储位置、编码、SHA-256
├─────────────────────────────────────┤ 头部长度（head_length）
│ 零填充到 64 KiB 的倍数                │
├─────────────────────────────────────┤ DATA 的起点（64 KiB 对齐）
│ DATA：块的存储字节                    │ 不压缩的块各自 64 KiB 对齐；压缩的块首尾相接
│ …                                   │
└─────────────────────────────────────┘ 总长（total_length）
```

头部（前言、目录、元数据节、块索引）是恢复开始前要读的全部；DATA 是内存和 tmpfs 文件的内容，按块取。

### 前言

| 偏移 | 字段 | 说明 |
| --- | --- | --- |
| 0 | `u8 magic[8]` | `"VMIASNAP"` |
| 8 | `u16 major` | 1。旧读者读错的改变才升（见"兼容"） |
| 10 | `u16 minor` | 0。容器层的兼容增补（前言或目录条目加字段、新特性位、新编码）时升 |
| 12 | `u32 preamble_length` | 前言的字节数，格式 1.0 是 128。读者读自己认识的字段，跳过其余，按这个长度找目录之后的东西；小于 128 的拒绝 |
| 16 | `u32 required_features` | 读者必须懂的特性位；有不认识的位就拒绝。1.0 为 0。第 0 位预留给外部块（见"内容寻址"） |
| 20 | `u32 compatible_features` | 读者不懂也可以忽略的特性位。1.0 为 0 |
| 24 | `u64 total_length` | 整个快照的字节数。读者把它和对象的大小（范围读的 `Content-Range` 给出）比较，不同就拒绝 |
| 32 | `u64 directory_offset` | 目录的偏移（1.0 写者总是写 `preamble_length`） |
| 40 | `u32 directory_length` | 目录的字节数，等于条数 × 条目大小 |
| 44 | `u32 directory_count` | 目录的条数 |
| 48 | `u32 directory_entry_size` | 每个目录条目的字节数，1.0 是 80。读者读自己认识的字段，跳过其余；小于 80 的拒绝 |
| 52 | `u32 data_alignment` | DATA 和不压缩块的对齐，1.0 写 65536（只是写者的保证，读者不依赖它的正确性） |
| 56 | `u64 head_length` | 从 0 到块索引末尾的字节数：恢复开始前要读的全部 |
| 64 | `u8 checksum[32]` | SHA-256，覆盖前言（本字段按零算）和整个目录 |
| 96 | 32 字节 | 写零。以后的次版本在这里或 `preamble_length` 之后加字段，零表示"没有" |

`checksum` 经目录里各节的哈希、块索引里各块的哈希覆盖了整个快照，所以它就是快照的身份：相同的值就是相同的内容。对象可以用它命名，签名（如果以后要）签的也是它。

**读的界限。** 写者保证 `directory_offset + directory_length ≤ 65536`；读者第一次范围读取前 64 KiB（对象更小时取全部），得到前言和目录，超出这个界限的快照拒绝为"损坏"。80 字节的条目可以放下七百多节，远多于需要。

### 节目录

每一节一个条目（一种节一条，不是今天那样每个映射、每个文件一节；见"记录的写法"）：

| 偏移 | 字段 | 说明 |
| --- | --- | --- |
| 0 | `u32 type` | 节的种类（下表），记录在快照里，永不重编号 |
| 4 | `u16 version` | 这一节的版本，格式 1 里每节从 1 开始 |
| 6 | `u16 codec` | 存储的编码：0 不压缩；其他值见"待定问题"的压缩编码。元数据节在 1.0 里都不压缩 |
| 8 | `u32 flags` | 第 0 位 `REQUIRED`：读者不认识这一节就拒绝。第 1 位 `HEAD`：节在头部里（`offset + stored_length ≤ head_length`）。第 2 位 `CHUNKED`：内容由块索引里各块的哈希校验，本条目的哈希为零（只有 DATA） |
| 12 | `u32` | 写零 |
| 16 | `u64 offset` | 节在对象里的偏移 |
| 24 | `u64 stored_length` | 存储的字节数（压缩后的） |
| 32 | `u64 length` | 原来的字节数（解压后的） |
| 40 | `u8 sha256[32]` | 原来字节的 SHA-256 |
| 72 | 8 字节 | 写零 |

目录里的节互不重叠，都在 `total_length` 以内，头部的节都带 `HEAD`；目录按偏移排序。读者在动任何东西之前检查这些，并检查每一节的种类和版本：

- 主版本比自己的新：拒绝，"the snapshot is of format 2.0; this worker reads format 1"。次版本比自己的新：照读。
- `required_features` 有不认识的位：拒绝，"the snapshot needs features 0x… that this worker does not have"。
- 不认识的节：不带 `REQUIRED` 就按偏移跳过（根本不取），带的拒绝，"the snapshot has a required section (type T, version V) this worker does not know"。
- 认识的节，版本比自己读的新：拒绝，"the snapshot's NAME section is of version V, newer than this worker reads (W)"。
- 不认识的编码：拒绝，"the snapshot's NAME section uses codec C, which this worker cannot read"。

### 节

| 节 | 编号 | 必需 | 内容 | 大小 |
| --- | --- | --- | --- | --- |
| HEADER | 3 | 是 | guest 架构、guest 页大小、CPU 模型（`GuestCpuModel`：格式、架构、基线、u32 特性字个数和特性字，第 2 版起加 u32 厂商，更早的读作 Intel；第 3 版起再加 u32 签名，即 CPUID leaf 1 的 EAX，更早的读作 0：没有记，给宿主的）、指令集是否强制执行（`X86IsaPolicy.enforced`）。读者遇到本构建没有的非零特性字时拒绝 | 约 100 字节 |
| CLOCK | 2 | 是 | 拍摄时 guest 的单调时间和实时时间 | 16 字节 |
| PROCESS | 3 | 是 | pid、vDSO 的 sigreturn 地址、信号处置表、进程级待决信号（siginfo 逐字段写）、umask、cwd、brk 的起点和当前值、comm、exe、cmdline、fd 软上限、worker 维护的 vDSO 页的基址和版本（没有则为 0）、新映射的默认权限（`GuestMemory.default_flags`：`mlockall(MCL_FUTURE)` 后的 `GUEST_LOCKED`）；后两项是追加的，没有则读作 0 | 几 KB（处置表 64 项、cmdline） |
| LIMITS | 34 | 否 | 紧跟 PROCESS：进程的硬 `RLIMIT_NOFILE`（`u64`，进程表里它的记录的，没设过的是实例的；0 是限制，照样恢复），第 12 版及更早的进程表不带它（见“进程表和身份”）。没有进程表的宿主不写；不认识它的读者跳过，给进程它自己调用者的硬限制 | 8 字节 |
| PROCESS_TABLE | 4 | 是 | 实例的进程表，逐记录写（见"进程表和身份"，格式在 `core/snapshot/snapshot_process_table.h`，就是今天的第 1 版） | 几百字节 |
| THREADS | 5 | 是 | 每个线程一条：tid、TLS（FS 基址）、`clear_child_tid`、寄存器记录（自带格式号，见"线程"）、信号掩码、备用栈、线程级待决信号，版本 1 起末尾加 GS 基址（版本 0 的记录读作 0；aarch64 恒为 0）。主线程在前 | 每线程约 1–3 KB（x86-64 带 AVX-512 的 XSAVE 分量约 2.7 KB） |
| REGIONS | 6 | 是 | 每个映射一条：起点、大小、权限（`GUEST_*` 位）、是否栈、映射的是什么：0 内存（内容在 DATA 的空间 0 里）；1 tmpfs 文件的共享映射（挂载名、inode 号、区域起点在文件里的偏移） | 每条约 30–60 字节；几十到几万条 |
| MOUNTS | 7 | 是 | 每个挂载点一条：前缀、文件系统种类、身份 | 几百字节 |
| TMPFS | 8 | 是 | 每个 tmpfs 一条：挂载名，然后各节点（同今天：inode 号、模式、属主、三个时间、大小、符号链接的目标）和各名字。普通文件的内容不在这里：节点带一个空间号，内容是 DATA 里那个空间的块 | 每节点约 70 字节加名字 |
| FILES | 9 | 是 | 每个打开文件描述一条：种类字（种类和记录的版本，`KERNEL_SNAPSHOT_KIND`）和该种类的记录。宿主管道里尚未读走的字节、生成文件的文本也在记录里 | 通常几 KB；管道内容最多是管道容量（64 KiB 到 1 MiB） |
| DESCRIPTORS | 10 | 是 | 每个 fd 一条：编号、指向 FILES 的第几条、`FD_CLOEXEC` | 每条 12 字节 |
| DNS_MAP | 11 | 是 | 实例的 fake-ip 名字表：两个地址池，然后每个名字一条（编号、名字）；只在表有地址池时写 | 几 KB |
| PREFETCH | 12 | 否 | 恢复时先取的块（见"惰性恢复"）：块索引里的序号，按优先次序 | 每项 4 字节 |
| CHUNKS | 13 | 有 DATA 时是 | 块索引（见"块"） | 每块 64 字节 |
| DATA | 14 | 有块时是 | 块的存储字节；`CHUNKED`，不带 `HEAD` | 内存的大小：MB 到 GB |

保存时写者按上表的顺序排头部里的节，块索引最后（它最大，只看元数据的工具可以不取它）。恢复时读者有随机访问，按依赖顺序处理，不看节在文件里的顺序：HEADER（先检查 CPU 和页大小，不能运行就什么都不改）、CLOCK、MOUNTS、TMPFS、REGIONS（内存先以可写方式映射，块填入后才设成记录的权限）、PROCESS、PROCESS_TABLE、DNS_MAP、FILES（全部建好后再处理 epoll 之类引用其他文件的对象，`link`）、DESCRIPTORS、THREADS。

### 记录的写法

每一节的负载（解压后）是 `u32 条数`，然后那么多条嵌套记录；只有一条的节（HEADER、CLOCK、PROCESS、PROCESS_TABLE）条数为 1。嵌套记录是 `u32 大小`，然后字段（`snapshot_open_record`/`snapshot_close_record`，读用 `snapshot_get_record`，`snapshot_more` 判断末尾是否有后来加的字段）。记录里还可以再有嵌套记录（进程表的每个进程、FILES 里 epoll 的每个关注项）。字段是 u8/u16/u32/u64，字符串是 u32 长度加字节（没有 NUL）。

所以每条记录都能各自在末尾增长，节的条数也没有上限，而目录只有十几条。

### 块

内存和 tmpfs 普通文件的内容切成块，块的字节在 DATA 里，块索引（CHUNKS 一节）说每一块在哪里。

**空间。** 块属于一个空间：空间 0 是 guest 的地址空间，起点是 guest 地址；空间 1 起是 tmpfs 的普通文件（TMPFS 一节里节点的空间号），起点是文件里的偏移。

**切法。** 块的边界从映射的起点算（文件从偏移 0 算），每 `chunk_size` 字节一块，最后一块可以较短；块的长度总是 guest 页的倍数。从映射起点算而不从绝对地址算，是为了让同一个库、同一个程序的代码段在不同的加载地址上切出同样的块，内容哈希相同（见"内容寻址"）。从未碰过的页和全零的页都读作零：整块都是这样的块不写，块索引里没有它，恢复时就是零。

**块的大小。** `chunk_size` 写在块索引的头上，是 2 的幂，64 KiB 到 16 MiB，读者接受这个范围内的任何值；1.0 写者用 **256 KiB**：

- 惰性恢复时一次缺页取一整块。块大，碰一页就要取很多（1 MiB 是 x86-64 的 256 页）；块小，请求多。但读者会把对象里相邻的块合成一个范围读（见"读"），所以请求的个数并不由块的大小决定，块可以取得较小。
- 去重以块为单位：一页变了，整块的哈希就变了，块小去重好。
- 块索引每块 64 字节：256 KiB 的块每 GiB 4096 块，索引 256 KiB；64 KiB 的块每 GiB 1 MiB 索引，对象存储上要多一次大的读。
- 256 KiB 是 Windows 64 KiB 分配粒度的倍数，是 64 个 x86-64 页、16 个 aarch64 页。

**块索引。** 头：`u32 chunk_size`、`u32 entry_size`（1.0 是 64，读者跳过认识之外的字段）、`u64 块数`；然后每块一条，按（空间，起点）排序：

| 偏移 | 字段 | 说明 |
| --- | --- | --- |
| 0 | `u64 start` | 空间里的起点（空间 0 是 guest 地址） |
| 8 | `u32 length` | 原来的字节数：`chunk_size` 或更短（映射、文件的末尾） |
| 12 | `u32 space` | 空间号 |
| 16 | `u64 stored_offset` | 存储的字节在对象里的偏移，在 DATA 以内 |
| 24 | `u32 stored_length` | 存储的字节数 |
| 28 | `u8 codec` | 同目录的编码；不压缩时 `stored_length == length` |
| 29 | `u8 flags` | 写零（预留：第 0 位"外部块"，见"内容寻址"） |
| 30 | `u16` | 写零 |
| 32 | `u8 sha256[32]` | 原来字节的 SHA-256 |

两条哈希相同的块可以指向同一段存储的字节（快照内的去重，1.0 写者可以不做），除此之外存储的范围互不重叠。读者在恢复开始前检查整个索引：每块的空间存在、在它的映射或文件以内、块之间不重叠、存储范围在 DATA 以内、编码都认识。惰性恢复时 guest 已经在运行，不能等到缺页时才发现一个读不了的块。

**对齐。** DATA 从 64 KiB 的倍数开始，不压缩的块的存储起点也是 64 KiB 的倍数（`data_alignment`）；压缩的块首尾相接，不对齐（对齐只对能直接映射的字节有用，压缩的块要先解压）。取 64 KiB 是因为它同时满足：Windows `MapViewOfFile` 的文件偏移粒度、16 KiB 页的宿主（Apple Silicon、aarch64 guest 的页）和 64 KiB 页的 arm64 内核。这样本地的不压缩快照可以把块直接 `mmap(MAP_PRIVATE|MAP_FIXED)` 到 guest 地址上，由宿主的页缓存按需读入（以后的优化，1.0 读者照样复制）。对象存储的范围读不需要对齐。

### 读

1. 取 `[0, min(64 KiB, 对象大小))`：前言、目录。检查 magic、版本、特性位、前言和目录的校验和、`total_length` 与对象的大小、目录的每一条（见"节目录"）。
2. `head_length` 超过已取的部分时，再取 `[64 KiB, head_length)`：所有元数据节和块索引，一次。小快照（今天测试里的都是约 100 KB，头部只有几 KB）一次读完。读者也可以第一次就多取一些。
3. 逐节验证哈希、解压、检查块索引（见上），然后按依赖顺序恢复。
4. 内存：急切恢复按对象里的顺序取全部块，相邻的块合成一个范围读（每个请求最多 4 MiB，同时几个请求）；惰性恢复见下。

读者不按节在文件里的位置推断任何东西，只按目录给的偏移；写者以后可以换顺序、在节之间留空，不影响读者。

范围读都带上第一次读得到的 `ETag`（`If-Match`），对象在恢复中途被覆盖时请求失败，而不是读到另一份快照的块；就算没有 `ETag`，哈希也会发现。

### 写

难处在于：头部在开头，可头部里有每一块的存储位置、长度和哈希，这些要写完数据才知道（压缩后的长度事先不知道）。三种做法：

- **(a) 全部算完再写。** 第一遍读内存、压缩、算哈希，压缩的结果放进临时文件或内存；然后写头部，再把临时文件抄过去。代价是多写一遍压缩后的全部数据（或者第一遍只为长度而压缩，第二遍再压一次，压缩的 CPU 加倍），而且这都发生在 guest 冻结的时候。
- **(b) 头部在前，先预留，最后填写。** 先写数据，头部的位置留着，写完再回到开头填上。要求输出能回到开头改一次：本地文件可以 `pwrite`；对象存储的分段上传可以最后上传第 1 段（分段按编号拼接，与上传的顺序无关）。
- **(c) 数据后面放一个尾部，开头放一个固定的指针。** 尾部可以顺序写出，但开头的指针仍要最后改，和 (b) 一样要能回到开头；读者还多一次往返（先读开头得到尾部的位置，再读尾部）。不放开头指针、只有尾部的做法要求读者先读对象的末尾，违背"先读开头"。

**选 (b)**，并让头部的大小在写数据之前就确定：

1. 线程冻结后，先把所有元数据节写进各自的缓冲（今天的写者已经这样缓冲每一节），大小就知道了。
2. 扫一遍内存决定有哪些块：映射表、宿主给的"从未碰过的页"（`KernelSnapshotSave.untouched`），再读一遍碰过的页判断是否全零（只读不压缩，按内存带宽算很快）；tmpfs 文件同样。块数知道了，块索引每条 64 字节，大小就知道了。于是 `head_length`、DATA 的起点都确定了。
3. 输出跳过头部（本地文件 `lseek` 到 DATA 的起点，中间是空洞），逐块读、算哈希、压缩、写出，同时在内存里的块索引里填上存储位置、长度和哈希。
4. 填好 CHUNKS、各节的哈希、目录和前言的校验和，把整个头部交给输出，写到偏移 0。

块索引留在内存里直到最后：1 GiB 的内存是 256 KiB，64 GiB 是 16 MiB，可以接受。冻结期间内存不变，所以第 2 步和第 3 步看到的是同样的页，块的集合在第 2 步就定了，第 3 步只填位置、长度和哈希。

**输出**（`SnapshotSink`，取代今天的 `SnapshotWriter.emit`）：顺序写的 `write`，加上最后一次的 `finish(head, head_length)`，把头部放到偏移 0。

- Linux worker：写 `FILE.partial`，最后 `pwrite` 头部、`fsync`、改名为 `FILE`，和今天一样。
- Windows worker：快照经控制管道送给客户端。在 `CONTROL_DATA` 帧之后、`CONTROL_DONE` 之前加一种 `CONTROL_HEAD` 帧（头部的字节），客户端把它写到 `FILE.partial` 的偏移 0，再改名。
- 对象存储（以后的上传者，见"待定问题"）：第 1 段是 `[0, P)`，`P` 不小于 DATA 的起点，也不小于存储对分段的下限（S3 要求除最后一段外每段至少 5 MiB）；上传者把这一段留在内存里，数据从 `P` 起按段上传，最后填好头部、上传第 1 段，再完成上传。整个快照小于 `P` 时就是一次普通的上传。
- 只能顺序写、不能回头的输出（管道接一个不会分段上传的程序）：不直接支持，先写本地文件再上传。

### 完整性

- 前言的 `checksum`：前言和目录。不对就拒绝："the snapshot's head is damaged"。
- 每一节：目录里的 SHA-256，按解压后的字节，读这一节时验证。不对就拒绝并说出是哪一节。
- 每一块：块索引里的 SHA-256，按解压后的字节（这样去重与编码无关），解压后验证。解压器只按块索引给的原长输出，多了少了都算损坏。
- 总长与对象大小不同、范围超出对象：拒绝，"the snapshot is truncated"。

块损坏时：

- 急切恢复（以及惰性恢复中 guest 开始运行之前）：恢复失败，说出块的空间和起点，"the snapshot's memory at 0x… is damaged"；什么都没有运行。
- 惰性恢复中 guest 已经在运行：重取（坏的可能是传输或缓存），最多重试几次；仍然不对，或者取不到（存储不可达、超时），进程不能继续，worker 在 stderr 说明（"lost the snapshot's memory at 0x…: …"）并结束整个实例，和别的宿主层致命错误一样。不给 guest 发 SIGBUS：这不是 guest 的错误，guest 也可能接住信号继续用错误的内存。

SHA-256 用 core 已有的 `core/sha256.{h,c}`。它是可移植的 C，每秒几百 MB；GB 级的内存在拍摄时会因此多冻结几秒，见"待定问题"。

### 惰性恢复

> 进度与完整架构见 [43-lazy-snapshot-cos.md](43-lazy-snapshot-cos.md)：已落地 `core/snapshot/lazy.{h,c}`、`core/snapshot/http_source.{h,c}`、`core/fetch/fetch.{h,c}` (`fetch_range_session_read`)、POSIX/macOS/Linux/Win32/Wasm 适配器、`GuestPaged` 47 位 64 MiB 高地址段与 CLI `--lazy`，并在 macOS 实跑通过 Mini COS 回归、`vmia.wasm` 真 Alpine COS 惰性恢复与无兼容模式 **Rosetta ↔ COS ↔ Wasm** 双向迁移（Linux/Windows/iOS 为交叉编译通过，尚未在对应宿主实机运行）。

从对象存储恢复时，先取头部、恢复元数据、建好映射，然后就让线程运行；内存的块在第一次被碰到时才取。

**core 的部分**（新的 `core/snapshot_lazy.{h,c}`）：

- 恢复时，块索引里的每一块（空间 0 的）记进一张"缺块表"，映射建好后不填内容，交给宿主设成"碰到就报告"（下面各宿主的做法）。没有块的页本来就是零，不进表。
- 一个填块服务：取块（经 `SnapshotSource.read`，见下）、验证、解压，然后经宿主原语把内容放进 guest 内存、设成映射当前的权限（`MmSpace` 记的，不是快照里的：guest 恢复后可能已经 `mprotect` 过），从表里删掉，叫醒等这一块的线程。取块在服务自己的线程上做，不在缺页的线程上做：缺页的线程可能正持有 core 的锁（在 `guest_copy_out` 里），也可能在信号处理函数或 Windows 的异常处理里，那里不能做网络 I/O 和分配内存。缺页的线程只把请求放进队列，等一个事件。填块服务不取任何 core 的锁（`KSYS_*`），也不碰 guest 内存。
- 预取：头部读完后，先按 PREFETCH 的次序取那些块，取完才放线程运行；然后（默认）在后台按地址顺序取其余的块，同时几个请求，缺页的请求插到队首。这样进程最终不再依赖存储。只按需取、不在后台取全部，是一个选项（短命的进程）。
- 写者怎样填 PREFETCH：每个线程的 pc 所在的块、栈指针上下各 64 KiB、TLS 所在的块、vDSO 页、brk 的顶。以后可以加"恢复时记下缺页的次序，下次拍摄时写进 PREFETCH"。
- 和内存操作的配合（`core/mm/mm.c`）：`munmap`、`mremap`、`madvise(MADV_DONTNEED)` 碰到缺块时，把块从表里删掉（之后那里是零或者不再映射，不能再填旧内容）；`mprotect` 不用管（填块时按当时的权限）。`fork`、`vfork` 之外不共享地址空间的 `clone`、再拍一次快照之前，先把所有缺块取完（1.0 的简单做法；以后再拍时没碰过的块可以照抄源快照里存储的字节，哈希相同）。`execve` 丢掉整张表。
- `KernelSnapshotRestore` 不再接 `(data, size)`，而接一个 `SnapshotSource`：`size`、`read(offset, length, out)`，可选的 `map`（本地文件的 `mmap`）。本地文件、Windows 客户端经管道提供的范围、对象存储（由不在沙箱里的一方实现）都是它的实现。

**Linux。** 首选 `userfaultfd`：恢复时把有缺块的映射登记为 `UFFDIO_REGISTER_MODE_MISSING`，服务线程读 uffd 的事件，用 `UFFDIO_COPY` 一次放进一整块（原子：guest 要么看不到这一块，要么看到完整的）并叫醒等待的线程。它的最大好处是宿主内核自己访问 guest 内存时（`read(fd, guest 的缓冲)`、`futex`、`recv`）也会等待填块，而不是返回 `EFAULT`，所以 core 和 worker 里把 guest 地址交给宿主系统调用的地方一处都不用改。共享映射（memfd）也支持。条件：内核允许非特权的 userfaultfd 处理内核态缺页（`vm.unprivileged_userfaultfd=1`，或者有 `/dev/userfaultfd` 的权限；只有 `UFFD_USER_MODE_ONLY` 时内核态访问不被处理，等于不可用），seccomp 不挡它。

不能用 userfaultfd 时的后备：缺块的页设成 `PROT_NONE`，引擎的 `SIGSEGV` 处理函数（`linux/shadow.c` 的 `on_fault`）在判断写监视和 guest 故障之前，先问缺块表：地址在缺块里就把请求交给服务、等它填完、返回重做那条访问。服务填块时先经 `/proc/self/mem` 把内容写进仍是 `PROT_NONE` 的页（私有映射允许这样写），再 `mprotect` 成映射当前的权限，所以 guest 看不到写了一半的块；共享映射经 memfd 写。这条路要求宿主系统调用不直接碰缺块（见下面的"拷贝路径"）。两者都不行（`/proc/self/mem` 不让写，如内核参数 `proc_mem.force_override=never`）时，只能急切恢复。

**Windows。** 没有 userfaultfd。缺块的页设成 `PAGE_NOACCESS`，向量异常处理（`windows/worker.c` 的 `shadow_exception`，aarch64 worker 的 `win_veh_handler`）先问缺块表，同 Linux 的后备。难处是私有内存（`VirtualAlloc`）没有第二个视图，填块时要先把页改成可写：在这期间不缺页的线程会看到写了一半的块。所以填块时先把要放的内容准备好，再用 worker 已有的打断机制（`kick_thread` 的 `SuspendThread`）停住其他 guest 线程，`VirtualProtect` 成可写、复制、改成映射当前的权限、放行；停住期间不分配内存、不取锁。一块 256 KiB 的复制约几十微秒，加上停线程，1 GiB 的内存总共多出不到一秒，分散在运行中。共享映射是 section 的视图，可以经另一个视图写好再改 guest 视图的权限，不用停线程。另一种做法是占位符（`VirtualAlloc2`、`MapViewOfFile3` 的 `MEM_REPLACE_PLACEHOLDER`）把填好的 section 原子地换进去，但那样私有内存就变成了 64 KiB 粒度的视图，`munmap` 一部分做不到，不采用。

**拷贝路径**（Linux 后备和 Windows 要做的；Linux 的 userfaultfd 不需要）：

- core 在宿主代码里读写 guest 内存（`guest_copy_in`/`out`/`string`、信号帧、vDSO 数据页、引擎翻译时读 guest 代码）：这是普通的 `memcpy`，缺页由上面的处理函数接住。所以处理函数不能只认 guest 代码里的故障：缺块的判断对任何线程、任何代码的访问都先做。
- 把 guest 地址交给宿主系统调用（`read`/`write`/`recv`/`send`、Linux 的 `futex`、Windows 的 `ReadFile`/`WriteFile`/`WSARecv`）：宿主内核遇到不可访问的页返回错误而不是缺页。这些地方在调用前要先让范围就绪：新的 `guest_memory_ready(memory, start, size)`，表空时它只是一次判断。最好的位置是 `guest_memory_prefix` 之后的那些调用点；实现时逐个找出交给宿主的 guest 地址，并加一个检查模式：宿主调用对缺块返回 `EFAULT`/`ERROR_NOACCESS` 时直接中止并说出调用点，测试时打开，找出漏掉的地方。
- 写监视：引擎把有翻译的可写页设成只读来发现自修改代码。缺块里的页恢复后还没执行过，不会有翻译，所以没有冲突；填块时的权限走 `MmHost.protect`，引擎之后照常加监视。

**急切恢复（后备）。** 不支持惰性的宿主（今天还没接的 worker）、本地文件（默认）、或者恢复的人要求（Linux 的 `ELFRUN_SNAPSHOT_FETCH=eager`、Windows 的 `--snapshot-fetch=eager`）：取全部块、填好，再放线程运行，与今天的行为相同，只是读的方式是范围读，可以并行。

### 内容寻址

块的哈希按原来的内容，块的边界从映射起点算，所以同一个程序和库的代码、同一个根文件系统读进来的页，在不同的快照里是同样的块。格式 1.0 里块的字节都在本对象的 DATA 里（自包含，一个对象就是一个快照），同一快照内哈希相同的块可以共用存储。

**扩展点：外部块。** 以后可以让块的字节放在单独的对象里，按哈希命名（例如 `chunks/<sha256 的十六进制>`），快照对象只剩头部（清单）和不共享的块：

- 块索引条目的 `flags` 第 0 位"外部"：`stored_offset` 无意义，字节在块存储里，键是 `sha256` 加 `codec`（存储的字节随编码不同）。
- 前言的 `required_features` 第 0 位：有外部块的快照必须由懂的读者读，1.0 读者看到这一位就拒绝，而不是在运行中途才发现取不到某块。
- 次版本加一（容器层的增补），不改主版本。
- 块存储在哪里由恢复的人给（worker 的配置），不写进快照：快照不含宿主路径和存储地址。

这样差量快照（只写和上一份不同的块）也是同一个机制。1.0 不实现，只保留上面的位。

## 保存什么

**内存。** 每个映射写一个 REGION。内容只写碰过且不全为零的页：Linux worker 用 `/proc/self/pagemap` 判断哪些页从未碰过（`linux_memory_untouched`，第 62、63 位），这些页和全零页都不写。保存时暂时给不可读的页加上读权限。**不允许任何访问的映射**（`PROT_NONE`：保护页、预留，V8 的 1 TiB
沙箱、macOS xzone_malloc 的 24 GiB 范围）不逐页扫：只存宿主还拿着页的那几段（`put_pages_tier_delta` 经 `held_run`
问 `MmHost.held`：Linux worker 用 `PAGEMAP_SCAN`（Linux 6.7，跳过没有页表的范围，1 TiB 的预留几微秒；更早的内核
逐批读 pagemap 的项，一次调用最多看 2^18 页即 1 GiB，约 0.7 ms，`linux_memory_held` 从停下的地方再问，1 TiB 共约
0.7 s：x86-64 容器，4 核 Intel Xeon 2.30GHz，Linux 6.18，强制 ioctl 失败的构建拍 1 TiB 预留里用过 1 MiB 的 guest，
交替 3 次，0.86–0.96 s，`PAGEMAP_SCAN` 0.010–0.011 s），受困的 worker 经 broker 的 `BIO_HELD`（每次调用同样有界，
broker 还要回答同一实例里其他 worker 的请求，不会被一整个预留占住）；没 MMU 的宿主看表里有的页；没有 `held` 的宿主
（macOS、Windows）用 `untouched` 一块一块问；`held` 失败时也退回 `untouched`，两者都说不出就不存，和以前一样，
不让快照失败：Landlock 下 fork 出来的 worker 打不开自己的 pagemap，见 90-known-defects.md）。用过一部分、又 `mprotect` 回 `PROT_NONE` 的预留里写过的字节，Linux
留着（CRIU 也存），以前快照跳过整个不可访问的区域，恢复后这些字节是零（审查 bands 时找到）。恢复时这样的页先把那
一段开成可读写、立即写入（不走懒恢复：那里的缺页是 guest 自己的；拍摄时也不放进冷块），`finish_memory` 再把整个
区域改回 `PROT_NONE`。这些页所在的节（PAGES、PAGES_COMPRESSED、PACK_PAGES）写版本 1（`begin_pages`，节的含义变了：
页可以落在不允许访问的映射里），别的映射的页仍写版本 0：只认版本 0 的旧构建遇到这样的快照按“节的版本比自己读的新”
拒绝（"the snapshot's compressed pages section is of version 1, newer than this worker reads (0)"，立即与懒恢复都是），
而不是把字节写进 `PROT_NONE` 的内存（77d2a6b9b 的 vmia 恢复版本 0 写法的这种快照，自己 `SIGSEGV`，退出码 139）；
没有这种页的快照照样给旧构建恢复。测试：`tests/linux/snapshot.c` 的 `protnone`（检查 L 的 `shadow-snapshot-protnone`，
`--root /` 下受困的 worker 经 broker 读，`shadow-snapshot-protnone-confined` 在自己的根下由 Landlock 限制、worker 自己读
pagemap，各有立即与懒恢复；检查 V 的 `tests/wasm/snapshot_ready.mjs`），原生运行就是答案；`tests/core/test_snapshot.c`
的 `check_page_versions` 钉住节的版本。私有文件映射按内容保存，恢复成匿名内存；实例共享的程序映像（[26-shared-images.md](26-shared-images.md)）也是私有映射，同样按内容保存，`GuestRegion.object` 记的映像对象不进快照。tmpfs 文件的共享映射（`GuestRegion.object` 不为零）不写页：REGION 在每个映射都有的字段后面多写映射的是什么（种类 1，tmpfs 的挂载名、inode 号、区域起点在文件里的偏移），字节在那个 tmpfs 的 TMPFS 节里，恢复时把恢复出的文件的内存对象重新共享映射到原地址（`restore_object_region`），所以恢复后映射仍是文件的视图，写入到达文件，跨宿主也一样。其他共享文件映射（宿主文件的，可写的和只读打开的都是）按种类 2（`REGION_PATH_FILE`）写入 guest 路径、区域偏移、`dev`/`ino`/`size` 与该范围的 SHA-256 摘要；文件的内容不在快照里，恢复的映射仍是那个文件的视图，写入到达文件。恢复时按原来的读写方式重新打开，校验文件身份与摘要后共享映射回原地址；文件变动过，或者同一路径上换了一个文件，就以 `ESTALE` 拒绝恢复（"mapped file ... changed since capture"）。所以拍完还让实例接着跑，又改了这个文件，那个快照就不能再恢复；`vmia snapshot --exit` 拍的可以。拍摄时不打开这个文件（`mapped_file_verify`）：身份由 `stat` 查，摘要从映射里读。同一进程关掉文件的任何一个描述符都会放掉它在上面的 POSIX 锁，SQLite 在它映射的每个 `-shm` 上都一直持有一把，丢了它，别的连接会把正在用的 `-shm` 截短。只读打开（`O_RDONLY`，`GUEST_SHARED_NO_WRITE`）的映射恢复后仍不能变成可写，例如 glibc 的 `gconv-modules.cache`。Windows worker 还不保存宿主文件的共享映射，拍摄时拒绝。检查是 `snapshot-shared-file` 和 `snapshot-shared-file-ro`。手工核对过：Codex 0.180.0 的数据目录是普通 `-v` 目录，打开着 7 个 SQLite 库时 `--exit` 拍快照，恢复后同一会话接着聊，也能开新会话，各库的 `integrity_check` 都是 ok。共享匿名映射（`MAP_SHARED|MAP_ANONYMOUS`、SysV 共享内存）按内容保存，恢复成共享映射（`MM_SHARED`）：Linux 上是共享的匿名内存，Windows 上是页文件 section 的视图（`windows/memory.c`）。Windows 的视图以 64 KiB 粒度为单位、占满它碰到的粒度，所以一个被 guest 切开的共享映射（`mprotect` 一部分、`munmap` 中间一页）的几段 REGION 若落在同样的粒度里，恢复时合成一次映射（`core/snapshot/snapshot.c` 的 `shared_run_end`：后面的 REGION 只要是共享的、起点在已映射的粒度里，就并入），段之间的空隙在所有页写入后再 `unmap`；快照里只有一个进程，这几段原来是不是同一个对象看不出来。Linux worker 上 `MAP_FIXED` 放进共享映射粒度里的私有映射，Windows 放不下（`windows/memory.h`），恢复报 "cannot map guest memory at 0x...: its address is taken, or this host cannot place it there"。

**线程。** 寄存器按 guest 架构自己的布局编码（`GuestAbi.context_encode`）。x86-64 记录（格式 1）包含通用寄存器、一个特性字、512 字节的传统 FXSAVE 区，以及 XSAVE 的 2、5、6、7 号分量（AVX、AVX-512），分量位置按 CPUID 0xd 决定。aarch64 有自己的记录格式。guest 栈上未返回的信号帧随内存保存；帧的布局由记录的 CPU 模型决定（`kernel_signal_set_cpu`，恢复时按记录重设），具名基线的帧用标准格式的分量位置，所以在另一台宿主上 `rt_sigreturn` 读得回来。另外保存信号掩码、线程级待决信号（含 `siginfo`，按原顺序重新排队）、备用栈、TLS（`fs` 基址）和 `clear_child_tid`。引擎的翻译不保存：新宿主会重新翻译（AOT 缓存里已有的直接加载）。

**进程。** 信号处置、进程级待决信号、cwd、umask、brk、comm、exe、cmdline、fd 软上限。

**进程表和身份。** guest 的 pid 和 tid 是进程表的编号（07-instance.md 7.5），从 1 开始。PROCESS_TABLE 一节逐字段写表里的内容（`core/snapshot/snapshot_process_table.{h,c}`）。恢复时进程保留原来的 pid，每个线程保留原来的 tid，worker 用 `kernel_ptable_set_host` 登记新的宿主身份。第 1 版的记录末尾可保存本次分配的身份和进程组的身份，节的末尾保存分配计数。旧快照装载时重建这些身份。

第 1 版（当前）：

```
u32 标准 uid, u32 标准 gid, u32 flags（KERNEL_PID_TABLE_*）, i32 最后分出的编号
u32 个数, 然后每个终端一条嵌套记录：u32 id, i32 sid, i32 前台进程组
u32 个数, 然后每个进程和线程一条嵌套记录：
  i32 id, tgid, parent, pgid, sid; u32 terminal; u8 state, kind, exit_signal, flags（KERNEL_PID_*）;
  i32 status; u64 user_ns, system_ns, start_ns, robust list 头; string comm;
  凭据：u32 uid, euid, suid, fsuid, gid, egid, sgid, fsgid; u64 五个能力集; u32 securebits;
        u8 no_new_privs; u32 ngroups, 然后各组;
  别的进程看到的程序（KernelPidProgram）：string exe, u32 长度, 然后 cmdline 的字节
```

只写非空的记录和有 id 的终端，所以一节只有几百字节，而表的内存有几百 KB。宿主身份（`host`、`host_thread`）、等待用的 `events` 计数和 `KERNEL_PID_HOST_GONE` 属于原来的宿主，不写，读时也丢掉（第 0 版里有）。状态、种类和标志的数值写进了快照，永不重编号。

后来的版本在记录和节的末尾加字段，写者用表达得了内容的最低版本，所以没用到新东西的快照仍能被旧 worker 读（各版的字段见 `snapshot_process_table.h`：第 2 版用户命名空间，第 4、5、8 版 Darwin 的身份和容器，第 9 版 `oom_score_adj`，第 10 版调度属性和 personality，第 11 版用户命名空间的 `max_user_namespaces`，第 12 版 `pdeath_signal`）。第 13 版在每条记录末尾（第 12 版的字段之后）加资源限制（`u32` 掩码，`rlimits_set` 的位；然后每个置位的限制 `u64` 软、`u64` 硬，软大于硬的拒绝），在节末尾加实例的 `RLIMIT_NOFILE`（`u8` 有没有调用者限制，然后 `u64` 软、硬；没有时两个都是 0，有时 `{0, 0}` 就是那个限制，`KernelPidTable.nofile_given`）。只有有进程设过自己的限制（`rlimits_set`：`setrlimit`、`prlimit`，fork 子进程从父进程继承的，恢复时按 PROCESS 一节重设的）才写第 13 版（写者先看它，再看第 12、11、10 版要的东西：要第 13 版时也写 10 到 12 版的字段）；12 及更早的读者明确拒绝它（"newer than this worker reads"）。这一版在合并 main 之前的分支上曾是第 10 版；main 先定下了第 10 到 12 版，于是改成 13。那个分支写的第 10 版快照没有发布过，这里按 main 的第 10 版读它，节末尾多出实例限制的 17 字节，以损坏拒绝。实例的 `RLIMIT_NOFILE`（Linux worker 总是从调用者那里拿到）单独不要第 13 版：否则每个 Linux 快照都是第 13 版，没碰过限制的客体的快照旧 worker 也恢复不了。进程的软限制另在它的 PROCESS 一节里（fd 软上限），硬限制在紧跟的 LIMITS 一节里；LIMITS 不是必需的节，旧 worker（恢复、`--handoff` 的检查、找根的清单）都按偏移跳过它。不放在 PROCESS 末尾，是因为清单（`core/snapshot/preflight.c` 的 `process`）读完已知字段后拒绝多余的字节：放在那里时 `--handoff` 的检查拒绝了整个快照（"invalid snapshot metadata"，check L 的 `shadow-snapshot-lazy-readers`），旧 vmia 的也会。恢复时进程表给没设过限制的进程恢复者的调用者的限制，`finish_nofile` 再把硬限制降到 LIMITS 一节的、软限制设成 PROCESS 一节的，不同于记录的就成为进程自己的限制（`rlimits_set`）。所以同一个 vmia 拍摄和恢复时，没碰过限制的进程的软、硬限制都照旧（截到恢复者的硬限制）；不认识 LIMITS 的旧 worker 给它自己调用者的硬限制。之后新开的进程（`vmia exec`）用实例的，即恢复者的调用者的。另一个进程 `prlimit` 改了它、它还没取走的标记（`KERNEL_PID_NOFILE_CHANGED`，33-task-observe.md 第 2.2 节）不写进快照：进程写 PROCESS 一节之前自己先取走（`put_process` 调 `kernel_process_take_nofile`），软限制因此是记录的新值，恢复照它。软限制 0、硬限制 0 都是限制，不是“没有”：PROCESS 一节的 fd 软上限 0 恢复成 0（描述符表不再把 0 读成没有上限），LIMITS 一节的 0 恢复成 0（`RestoreState.has_limits` 记有没有这一节，不再拿 0 当“没有”）；原先 `{0, 0}` 的进程拍得下、恢复不了（"the snapshot's resource limits are damaged"），`{0, 5}` 恢复成 `{5, 5}`。测试：`tests/linux/run.sh` 的 `shadow-snapshot-limits-zero`（两个子进程分别在 `{0, 0}`、`{0, 5}`，恢复后照旧，开不出描述符，后者提到 `{5, 5}` 后开到 4），`shadow-snapshot-limits-prlimit`（子进程在一次 `nanosleep` 里时被 `prlimit` 改成 64，接着被拍摄，恢复后开到 63）和 `shadow-snapshot-limits-none`（在 `ulimit -Sn 1000; ulimit -Hn 4000` 下启动、从没设过限制，在更高的限制下恢复后仍是 1000/4000；`-lower` 在 `ulimit -n 200` 下恢复，是 200/200）。恢复时 `RLIMIT_NOFILE` 截到恢复者的调用者的硬限制（`snapshot.c` 的 `clamp_nofile`，实例的和每条记录的，软不超过硬），与原生一样客体不能借快照把硬限制提过启动它的那个进程的；别的限制照原样恢复。描述符表的软限制（PROCESS 一节）不超过记录的硬限制，表再按记录重设（`finish_nofile`）。第 12 版及更早的快照没有限制，进程用恢复者的调用者的。

（以下第 0 版和升级规则属于旧流，迁移到格式 1 时删掉，见"迁移到格式 1"。）第 0 版是表的内存原样（魔数 "EKTP"、表版本、大小，然后终端、1024 条记录、1024 个程序），在两种构建里布局不同，`core/snapshot/snapshot_process_table.c` 把两种都按当时的样子写了下来：

| 表版本 | 构建 | 记录 | 头部 |
| --- | --- | --- | --- |
| 2 | c5f142a 到 0289191 之前 | 104 字节，没有凭据 | reserved、锁、last、reserved |
| 3 | 0289191 起，到第 1 版之前 | 320 字节，带凭据 | flags、锁、last、标准 uid、标准 gid |

更早的（记录 96 字节、c5f142a 之前的）读不了，拒绝："the snapshot's process table (version 0) is damaged: it is not a process table of version 2 or 3"。

**升级规则。** 旧形式缺的东西，取一个新进程在恢复它的 worker 上会得到的值：

- 表版本 2 的记录没有凭据：每个进程和线程得到这个 worker 的 `--user`（Linux 的 `ELFRUN_USER`）给第一个进程的身份，没有 `--user` 时是 root（`kernel_cred_initial`）。
- 表版本 2 的头没有标准用户和 set-ID 设置：取这个 worker 的（`kernel_identity`：`--user` 和 `--allow-setuid`）。
- 有凭据的形式（表版本 3、第 1 版）保留快照里的凭据，worker 的 `--user` 不改变它们。

恢复的线程结束时照样走它的 robust list（`kernel_task_exit`），`get_robust_list` 读得到原来的头；`/proc/PID` 照样显示 exe 和 cmdline。

**实例的共享状态。** 实例的进程都映射同一个 `KernelInstanceShared`（`core/instance.h`）：进程表，loopback 网络的表和它的锁字，以及 DNS 的 fake-ip 表和它的锁字（10-network.md）。快照保存其中的进程表和 fake-ip 表。DNS 的应答缓存（10-network.md 的"The answer cache"）也不保存：它的寿命按活实例的单调时钟计，恢复后的实例从空缓存开始，重新去问。loopback 表不保存：恢复后的 worker 照常格式化一张新表，只含它自己的 `ELFRUN_PUBLISH` 端口。这是正确的，因为 socket 本来就不跨恢复存在（见下面的 CLOSED），表里原先的每一项都属于已经关闭的 socket；guest 关闭的端口在恢复后可以重新绑定（`tests/linux/snapshot.c` 检查这一点）。

**fake-ip 名字表。** 共享状态里还有 DNS 的 fake-ip 表（10-network.md 的"DNS 策略"）。它和 loopback 表不同，必须保存：guest 的内存里可能留着解析得到的假地址（例如 glibc 或程序自己的缓存），恢复后连接这些地址时，出口处理要能把地址映射回同一个名字。所以表有地址池时写 DNS_MAP 一节：地址池，加上每个名字和它的编号（编号决定 IPv4 和 IPv6 地址）。恢复时要求这个 worker 的 DNS 设置给实例配置了相同的地址池（`KERNEL_DNS_MAP_POOLS` 取得，`KERNEL_DNS_MAP_CONFIGURE` 比较），再用 `KERNEL_DNS_MAP_INSERT` 把每个名字放回原编号；否则拒绝："the guest holds fake-ip addresses: restore it with the DNS setting it ran with (the same fake-ip pools)"。没有 fake-ip 的实例不写这一节。

**挂载。** 每个挂载点按种类和身份记录，恢复时要求新 worker 在同一前缀有同种、同身份的文件系统：

| 文件系统 | 种类 | 身份 | 恢复时 |
| --- | --- | --- | --- |
| `dir_fs` | `dir` | 宿主路径（Windows：`GetFinalPathNameByHandle` 的 UTF-8） | 可重新绑定：`ELFRUN_ROOT`、Windows 的 `--mount /GUEST=DIR` 可以指向别处，包括另一种宿主上的目录 |
| procfs、sysfs、devfs | 各自的名字 | 无 | 总是相同 |
| `/etc/hosts`、`/etc/hostname`、`/etc/resolv.conf`（网络身份的文件挂载，`core/fs/filemount.h`） | `etc-identity` | 文件名 | 内容由 `core/net/identity.h` 生成，各处相同，只需同名 |
| imagefs | `imagefs` | 镜像的 sha256 | 必须是同一个镜像 |
| tmpfs | `tmpfs` | 挂载名（`kernel_tmpfs_attach` 的名字：`/dev/shm`、`/tmp`、`/`） | 内容在 TMPFS 节里，恢复进恢复方同名的 tmpfs（必须是空的），inode 号不变；Linux 和 Windows 的 `/dev/shm` 同名，可以互相迁移 |
| GPU 驱动（`--gpu` 时 core 挂的 `/usr/lib/vmia` tmpfs 和 libglvnd、Vulkan 的 ICD 清单，`core/fs/gpu_driver.h`） | `tmpfs`（`/usr/lib/vmia`）、`gpu-driver`（清单） | 挂载名；清单无 | **随设备提供**（`KernelFsSnapshot.supplied`）：文件是运行时自己的、每次带 GPU 启动时重新做出来，不写 TMPFS 节。恢复方没有这个挂载（没有 GPU，例如原生 `vmia restore` 浏览器页面的 shell）时照样恢复，没有它；有时要同种，身份不比。驱动库的私有映射（`dlopen` 留下的就是这种，描述符已关）按私有内存保存，所以用着 GL 的程序能拍。进程打开着驱动文件的描述符、或共享映射着它时拍摄拒绝："descriptor N is a file of /usr/lib/vmia, which the runtime supplies with the GPU and a snapshot does not hold"、"a mapping at 0x... is of a file of /usr/lib/vmia, ..."。试过按路径保存描述符、恢复时重开：浏览器页面载回后，非隔离页面里描述符没有回来，隔离（多线程）页面里载回的 shell 卡住，所以仍拒绝（检查 H 的 `refused with core's reason`）。页面载入快照时与启动时一样带 GPU 和音频（`embed/web/worker.mjs`），映射过驱动库的会话载回后仍有 GPU |
| overlayfs（`core/fs/overlayfs.h`） | `overlay` | 各层的种类和身份，上层在前，逗号分隔（如 `dir:/up,dir:/rootfs`） | 每层都可重新绑定时整个 overlay 可重新绑定：Linux worker 的 `ELFRUN_ROOT_UPPER` 覆盖层恢复时照样给 `ELFRUN_ROOT` 和 `ELFRUN_ROOT_UPPER`（可以是别的目录，但内容应当是拍摄时的上层，打开的文件按路径重新打开）；否则身份要相同。有一层不能保存时拍摄被拒绝并说明是哪一层：Windows `--rootfs-writable` 的 tmpfs 上层是 "the overlay's upper layer is a tmpfs, ..."；Windows 的 `--rootfs-upper DIR` 以宿主目录为上层，可以拍，也可以接 Linux 的 overlay |

MOUNT 记录：string 前缀，u32 标志，string 种类，string 身份，u8 位标志（位 0 可重新绑定，位 1 随设备提供），u8 pack（`snapshot_read_mount`，`core/snapshot/preflight.c`）。位 1 是后加的，节的版本没变：只认位 0 的构建读到 2 或 3 时判记录损坏，拒绝恢复，而不是悄悄少一个挂载。

**打开的文件。** 每个打开文件描述只写一次（多个 fd 共享同一描述时，恢复后仍共享），按种类恢复：

| 种类 | 编号 | 保存 | 恢复 |
| --- | --- | --- | --- |
| PATH | 1 | 挂载表里的路径（`describe_file`）、偏移、打开标志，和文件的类型、设备号、inode 号 | 经挂载表重新打开（去掉 `O_CREAT`、`O_EXCL`、`O_TRUNC`），再 seek 回去；已删除的文件（` (deleted)`）拒绝。类型必须相同。设备号和 inode 号只在同一个文件系统里可比：挂载点是拍摄时那个（身份相同）时必须相同，否则拒绝（"changed identity"：文件在拍摄之后被换掉了）；挂载点被重新绑定到另一个目录时（身份不同，包括另一种宿主看到的同一个目录：Linux 的 `st_dev`、`st_ino` 和 Windows 的卷序列号、文件 ID 对每个文件都不同）不比，和 `--remap` 一样按路径找（`RestoreState.rebound`，`tests/linux/run.sh` 的 `shadow-snapshot-rebound`、`shadow-snapshot-replaced`）。第 1 版：overlay 的合并目录读到中途（位置过了第一个名字）时，偏移是名字的 cookie，不再是条目序号（14-unix-sockets.md 第 6 节“目录的位置”）；其它 PATH 记录仍写第 0 版，旧构建照样读。恢复第 0 版的合并目录时，序号（0 “.”、1 “..”、之后按名字字节序的第几个）换成同一处的 cookie（`kernel_overlayfs_position_of_entry`）：已读的名字都排在未读的之前时正好，否则拒绝（"the directory ... was open part way through its listing (entry N) in a snapshot of an earlier vmia, which counted entries: no position here goes on from that entry exactly"），而不是重复或漏掉名字。旧构建拒绝第 1 版（"newer than this worker reads (0)"） |
| CLOSED | 2 | 没有快照钩子的 socket，包括 loopback 映射的 socket | 一个读、写、收发、`connect`、`bind`、`getsockname` 都返回 `ECONNRESET`、poll 报告出错的描述：连接不跨恢复存在（10-network.md）。`listen` 和 `accept` 得到 `EOPNOTSUPP`，因为 `core/net/socket.c` 不把它们转给内核 socket |
| EVENTFD | 3 | 计数值、semaphore 标志、打开标志 | 同值重建 |
| TIMERFD | 4 | 时钟、是否启动、到期时间（guest 时钟上的）、间隔 | 同值重建；因为 guest 单调时钟接得上，到期时间不需要换算 |
| EPOLL | 5 | 每个关注项：目标 FILE 的序号、fd、事件、data | 所有文件建好后再关联 |
| SIGNALFD | 6 | 掩码、打开标志 | 同值重建 |
| PIPE | 7 | 实例共享匿名管道的键、容量、创建者 UID/GID、打开标志和权限位（第 1 版）；可读端按顺序记录各缓冲槽的起止位置和未读字节；第 3 版记录 `O_ASYNC`、接收者编号、信号、注册 FD 和凭据，第 4 版增加接收者的生命周期身份 | 按键重建 core 共享队列，保留槽位占用、缩容条件和写端就绪；第 0 版恢复为默认权限 `0600`，第 2 版支持独立的重开写端和双向端，仍用于没有异步设置的描述 |
| TMPFS | 9 | tmpfs 的文件（有名字或已删除）：挂载名、inode 号、偏移、打开标志 | 按 inode 在恢复出的同名 tmpfs 里打开（`kernel_tmpfs_open_node`）；已删除的文件恢复后仍没有名字，`nlink` 为 0 |
| GENERATED | 8 | 生成的文件（`core/fs/kernfs.c` 的 blob：procfs、sysfs、`/etc` 的身份文件）：打开时生成的文本、偏移、inode、打开标志 | 原样重建，从原来的偏移继续读；和 Linux 不同，打开之后内容不再变化本来就是 blob 的语义 |
| HOST_STREAM | 64 | worker 的哪个标准流（Linux 按 dev/ino 认出 fd 0–2；Windows 按 `GetStdHandle` 打开时的标记）、打开标志 | 绑定到新 worker 自己的标准流 |
| HOST_PIPE | 65 | 管道的键、哪一端、打开标志和未读字节；第 1 版起记录队列容量，第 2 版记录 guest 创建者 UID/GID | 按键配对，以保存的容量创建管道，再写回字节。第 0 版沿用宿主默认容量，必要时为排队字节扩容 |

`AF_UNIX` socket 不按 CLOSED 处理：它的队列、对端和传递中的文件在实例的共享内存里（14-unix-sockets.md），恢复成重置的 socket 会悄悄丢掉排队的数据。所以快照连同排队的消息一起保存它（`unix_snapshot`，274880a9 起），恢复时在实例的区域里重建；保存不了的情况（消息里带着正在传递的描述符、监听 socket 还有没 accept 的连接、其它状态）拒绝，消息指明描述符（"descriptor N (socket:[…]) is an AF_UNIX socket a snapshot cannot carry (...)"）。`tests/linux/run.sh` 的 `snapshot-unix` 检查恢复后的进程读得到快照前写进 `socketpair` 的字节。详见 14-unix-sockets.md 第 10 节。

Linux 用 `tee()` 复制宿主管道的内容，Windows 用 `PeekNamedPipe`。两者共用 HOST_PIPE 记录，以字节流表示未读数据。Linux 和 Windows x86-64 worker 新建的匿名管道使用实例共享队列。core 用 PIPE 记录保存创建者的文件系统 UID/GID、权限和缓冲槽，恢复时各端按队列键关联，各打开描述恢复自己的状态标志。异步接收者在恢复后的 guest 进程表里按编号和生命周期身份匹配，身份已经消失的接收者会被清除。读取第 3 版时按快照进程表中的编号补齐身份。即使原注册 FD 已关闭也保留 `si_fd`。恢复先去掉用来重建队列的临时对端，再启用订阅。早期共享管道写出的 HOST_PIPE 第 2 版仍由原有恢复路径读取。缺少快照钩子的文件（设备、procfs 的目录等）会让快照失败，错误信息给出 fd 号和名字。

**文件锁。** 打开文件描述持有的 flock 锁和 OFD 锁、进程经它取得的 POSIX 锁，在描述的 FILE 节后面写一个 FILE_LOCK 节（20）：描述的序号、锁的个数，每把锁的种类（`KernelLockKind`：0 POSIX、1 OFD、2 flock）、读或写、起止字节（含两端，`INT64_MAX` 表示到文件末尾）。没有锁的描述不写这一节，所以没有锁的快照旧构建照样读得了；有锁的快照旧构建不认识这一节，拒绝恢复，而不是悄悄丢掉锁。锁从它所在的地方列出（`core/fd/sys_file.c` 的 `kernel_files_locks_held`）：实例的锁表（tmpfs、共享管道、Windows 的宿主文件）、宿主内核（`KernelFileOps.held_locks`：Linux 读 `/proc/self/fdinfo/FD` 的 `lock:` 行，等待者和租约不算）、core 自己的表。恢复在所有文件就位之后经同一条路径不等待地重新加锁（`kernel_files_lock_retake`）；锁被别的进程占着（拍摄时的进程还在运行、还持有宿主文件的锁）时恢复失败："descriptor N's flock lock is held by another process now"。macOS 的宿主不能列出锁（`held_locks` 为 `-ENOSYS`），宿主文件上的锁在那里不保存（90-known-defects.md）。测试：`tests/linux/run.sh` 的 `shadow-snapshot-locks`（宿主文件和 `/dev/shm` 文件上的三种锁，恢复后由子进程检查）。

core 恢复自己的种类，宿主种类由 worker 交给恢复的 `host_kinds` 表恢复（`host/posix/host_file.c` 的 `host_file_snapshot_kinds`，`windows/host_file.c` 的 `windows_file_snapshot_kinds`）。

## 时钟

guest 的 `CLOCK_MONOTONIC`、`_RAW`、`_COARSE` 和 `CLOCK_BOOTTIME` 等于宿主单调时钟加一个实例级偏移（`core/task/clock.h`）；`CLOCK_REALTIME` 用宿主的墙上时间，因为墙上时间各处都一样，只加上 guest 自己设过的差（见下面"实例的墙上时钟"）。偏移平时为零，恢复时设为"快照里的 guest 单调时间 − 新宿主的单调时间"，所以恢复后的单调时钟从拍摄时的值继续走，不会倒退，也不会把停机的时间算进去。

偏移只存在于 guest 时钟这一层，与宿主无关：快照里是 guest 时间，不是哪个宿主的时间，所以从 Linux 到 Windows（`QueryPerformanceCounter`）照样接得上。宿主的取样函数（每个宿主 `host_sync.c` 里的 `host_clock_sample`）只给宿主时间，由 core 的 `kernel_clock_call`（`core/task/clock.c`）加上偏移。

凡是 guest 能看到的时间都走 `kernel_clock_monotonic_ns`：`clock_gettime`、vDSO 的数据页（`core/task/vdso.c` 把偏移计入 vvar 的单调时间基准；x86-64 的页由时钟维护者按 guest 时钟刷新，见下）、模拟的 RDTSC（`linux/shadow.c` 的 `read_tsc`）、`/proc/uptime`、timerfd、futex 和带 `TIMER_ABSTIME` 的 `clock_nanosleep`。只有在调用以宿主时钟为准的宿主接口时才用 `kernel_clock_to_host` 换算（Linux worker 的 futex 和绝对睡眠）。

### 一个实例一个时钟

偏移是每个宿主进程的全局量（`core/task/clock.c`），fork 随内存复制。可是并非实例的每个进程都由
已有正确偏移的进程 fork 而来：`vmia exec` 的进程和 Linux 上 vfork 加 execve（`posix_spawn`）的
新程序由 zygote 的 worker 运行（`host/linux/zygote.h`），zygote 在恢复设偏移之前就 fork 好了；
Darwin 的 exec worker 由监管进程新启动；Windows 的 `vmia exec` 进程也是新启动的。原来它们的偏移
是 0，读的是宿主的单调时钟：同一个实例里两个进程的 `CLOCK_MONOTONIC` 差着"快照的 guest 时间
减恢复时宿主的单调时间"，跨主机恢复后可以是几天，方向也可以是往回（`tests/linux/snapshot.c`
的 `peer-clock` 在修之前测到快照后 1 秒恢复时 exec 的进程和 `posix_spawn` 的子进程都超前约 1 秒）。
共享内存里由一个进程写、另一个进程比较的时间（lease 的期限、loopback 的 TIME_WAIT、DNS 应答
缓存、`/proc/PID/stat` 的启动时间、电源和 coalition 的时间）也就跟着错。

现在实例的偏移也在它的共享内存里（`KernelInstanceShared.clock`，`KernelClockShare`）：恢复
（`restore_clock` → `kernel_clock_restore`）设本进程的偏移并发布；自己加入实例的进程
（`kernel_local_instance_init` 不格式化时）和 fork 出来的进程（`kernel_local_instance_forked`，
zygote 的 worker 就是）取已发布的值（`kernel_clock_join`）。会话快照的成员各自恢复自己快照里的
guest 时间，彼此差几毫秒：第一个发布的设定偏移，后来的取两者中较大的（谁的时钟都不往回走），
恢复屏障（`posix_snapshot_restore_member_barrier`）之后每个成员再取一次，于是全都相同。在一个
进程里恢复整个会话的宿主（WebAssembly、ESP32）只有一个偏移，取到的就是最大的那个。Darwin 的
调试开关 `boot-clock` 在已恢复的实例里不再改写偏移。测试：`tests/core/test_instance.c` 的
`check_clock`，check L 的 `shadow-snapshot-peer-clock`（和它在原生上的 `peer-clock-host`）。
Windows 的会话恢复没有走 posix 的屏障，成员之间可能留下毫秒级的差（90-known-defects.md）。

### 实例的墙上时钟

实例是 guest 的内核，墙上时钟也就是实例的，如同 Linux 的是整台机器的（`KernelClockWall`，在
`KernelClockShare.wall`，即实例的共享内存里）：`CLOCK_REALTIME`、`_COARSE`、`CLOCK_TAI` 和
`CLOCK_REALTIME_ALARM` 等于宿主墙上时间加 `realtime_offset`。偏移平时为零；有 `CAP_SYS_TIME` 的 guest
用 `clock_settime(CLOCK_REALTIME)` 或 `settimeofday` 设时间时改它（宿主的时钟从不被改），实例的每个
进程随即读到新值：系统调用直接读共享的偏移，vDSO 的数据页在设时间的进程里于调用返回前刷新、在其他
进程里于它们下一次系统调用时刷新（`KernelClockWall.generation`，`guest_vdso_clock_tick`）；
`TFD_TIMER_CANCEL_ON_SET` 的 timerfd 被取消（`kernel_timerfd_realtime_changed`），以 `CLOCK_REALTIME`
为准的绝对睡眠和定时器按原有的复查跟上。`settimeofday` 设的时区是内核的 `sys_tz`，`gettimeofday` 原样
给回；第一次只设时区且 `tz_minuteswest` 非零时，按 Linux 的 `timekeeping_warp_clock` 把时钟从本地时间
拨到 UTC。实例还有一个 RTC（`core/fs/rtc.h`：`/dev/rtc0` 与 `/sys/class/rtc/rtc0`），它的时间是宿主
墙上时间加 `rtc_offset`，与系统时钟分开，如同机器的硬件时钟；有它，Linux 的闹钟时钟
（`CLOCK_REALTIME_ALARM`、`CLOCK_BOOTTIME_ALARM`）才能读、能睡、能建定时器（需要 `CAP_WAKE_ALARM`），
没有 RTC 的原生机器上它们是 `EINVAL`、`EOPNOTSUPP`。

快照的 `SNAPSHOT_CLOCK` 在记录末尾追加 `realtime_offset`、`rtc_offset` 和时区（旧的读者读到实时时间就
停下），恢复时放回实例：guest 设的时间在新宿主上与真实时间仍差同样多。

差别：没有系统调用的进程看不到别的进程设的新时间，直到它下一次系统调用（Linux 立即可见）；
文件时间戳仍取自宿主文件系统，不随 guest 设的时间变；没有 `adjtimex`、`clock_adjtime` 的调整，也没有
RTC 的中断（`RTC_AIE_ON` 等是 `ENOTTY`，read 是 `EINVAL`）。测试：check L 的 `shadow-clock-set`
（`tests/linux/clock_set.c`，`--user 0` 运行；它在宿主上原生运行会改宿主时钟，所以 L 不跑原生那一遍，
在没有 RTC 的原生机器上手动跑过无 RTC 的分支）。

### 宿主一侧的期限用哪个时钟

规则：guest 能看到的时间（它的超时、定时器、睡眠、文件和进程表里的时间）用 guest 的时钟
（`kernel_clock_monotonic_ns`），快照里存的也是 guest 时间，恢复后 guest 时钟接着走，不用换算；
宿主自己安排的事（限频、轮询的间隔、看门狗、引擎的节奏、录制）用宿主的时钟
（`host_clock_monotonic_ns`、`host_clock_coarse_ns`），它们不进快照，也不随恢复改的偏移移动。
引擎（`engine/shadow/`）不属于任何宿主、不链接宿主的段，它的节奏（watch 的保持和复查、
`request_reentry` 的催促）用宿主经引擎的宿主表给的时钟（`X86ShadowHost.monotonic_ns`、
`AArch64ShadowHost.monotonic_ns`，宿主填 `host_clock_monotonic_ns`，引擎测试填它们自己的
`CLOCK_MONOTONIC`）；这一项必填，没有时引擎的 init 拒绝，而不是退回到 guest 的时钟。
把宿主的期限记在 guest 时钟上、跨过一次恢复再比较，就是 Darwin relay 的那个错误（PR #37，它的
"Darwin 上恢复的子进程的结束"一节）：恢复把 guest 时钟往回拨多少，下一次扫描就晚多少。反过来，
把 guest 的定时器存成宿主的绝对时间再进快照，会在另一台开机时长不同的机器上提前或推迟。

审计（2026-12，读代码）的结论：

- core 的 guest 定时器都在 guest 时钟上：timerfd（快照存 guest 的到期时间）、`ITIMER_REAL` 和
  POSIX 定时器（`core/task/timer.c`；快照还不存它们，31-timers.md 第 4 节）、停车的超时
  （`KernelPark.timeout_ns`，快照第 2 版存 guest 时间）、futex、epoll、poll、select、socket 的
  超时、`clock_nanosleep`、SysV IPC、tty、lease、Darwin guest 的 kevent 定时器。只在一次调用里
  算出又用掉的相对时间（`host/win32/signals.c`、`host/darwin/darwin_guest.c` 的 `wait_signal`、
  `host/posix/poll_wait.c`）不跨恢复。
- 交给宿主的绝对时间经 `kernel_clock_to_host` 换算：Linux worker 的 futex（`blocking_until`、
  `host_word_wait`），录制的期限（`core/instance/record.c`）。
- WebAssembly 和 ESP32 的 worker 把 guest 的期限换成"现在起还有多久"再交给 JavaScript
  的 `setTimeout` 或宿主的等待（`instance_step`、`sched_idle`）；JavaScript 一侧（`embed/js`、
  `embed/web`、`embed/wisp`）只用 `performance.now`、`Date.now` 和相对的定时器，不碰 guest 时钟。
- 改成宿主时钟的：影子引擎的写监视（`engine/shadow/watch.c` 的保持和审计时间，`ShadowWatchOps.now_ns`）
  和 aarch64 引擎催线程重进的节奏（`next_kick_ns`）。今天它们没有跨过恢复的值（恢复在新 worker 里、
  引擎开始之前），但它们是引擎自己的节奏，不该随偏移移动。
- 改成 guest 时钟的：Linux 解释器引擎模拟的 RDTSC（`host/linux/interp_x86_64.c` 的 `read_tsc`）
  原来读宿主的单调时钟，和影子引擎（`guest_clock_counter`）不一样；加入已恢复实例的进程有了
  偏移之后两者会不同。
- 仍在 guest 时钟上、但不跨恢复的宿主一侧期限：会话快照的协调期限（`host/posix/snapshot_session.c`，
  只在拍摄时）；M:1 和 M:N 调度器的时间队列（`core/sched/sched.c`）里 wake relay 的一次轮询
  （`core/event/wake.c` 的 `relay_timer`，最多 250 ms，每次轮询重排），WebAssembly、ESP32
  在第一次 step 之前就恢复完，队列里还没有它。将来在已经运行的调度器里恢复，要先重排它。
- Darwin relay 的 `child_rescan_ns` 由 PR #37 改成宿主时钟（不在本分支）。

## 冻结：所有线程停在安全点

控制线程（`linux/worker.c` 的 `take_snapshot`）：

1. 取 `KSYS_LOCK_SIGNAL`，调用 `kernel_signal_freeze(&control_task)`，即 `kernel_signal_stop_others(task, KERNEL_STOP_PARK)`。它设 `process->freezing`，此后 `kernel_signal_deliverable` 对每个线程都报告一个 SIGSTOP 位，所以正在睡眠的等待以 `EINTR` 结束，之后经 `GuestAbi.syscall_restart` 重做；正在运行 guest 代码的线程经 `HostThread.interrupt` 被打断，停到安全点。
2. 同一个调用放下锁（`kernel_block_begin`）等所有线程都停下或正在结束：线程停下（`kernel_signal_park`）或离开线程表（`kernel_task_unlink`）时经 `kernel_signal_stop_woken` 叫醒它，每 10 ms 再打断一次还在跑的线程（打断可能早于宿主调用开始睡眠），返回前重新持锁。
3. 线程在两个地方停下（`kernel_signal_park`）：`handle_syscall` 在系统调用退出之后，以及 `safe_point` 在投递信号之后。停下时 guest 寄存器完整地在 `task->regs` 里，线程不持有任何内核锁。
4. 写快照，然后 `kernel_signal_thaw(process)` 放行（`snapshot-exit` 则直接退出）。

**与 `execve` 共用一个原语。** "让本进程的其他线程都离开 guest 代码并等它们做到"只有一份实现，`kernel_signal_stop_others(task, how)`（core/task/sys_signal.h）：标记线程、经 `HostThread.interrupt` 打断、等待时放锁和重新持锁、10 ms 的再打断、线程停下或离开时的唤醒都在这里。两个调用者只差处置：`execve` 的 `kernel_exec_end_threads` 用 `KERNEL_STOP_END`（标为 `exiting` 并挂 SIGKILL，线程到达内核时结束，等它们离开线程表），快照用 `KERNEL_STOP_PARK`（设 `freezing`，线程停在 `kernel_signal_park` 直到 `kernel_signal_thaw`）。宿主只需提供 `HostThread.interrupt`、在系统调用退出和安全点调用 `kernel_signal_park`、在线程结束时 `kernel_task_unlink`。Windows x64 worker 三者都有：`HostThread.interrupt` 是 `windows_thread_interrupt`（引擎的 kick、线程的中断事件、内核等待），`handle_syscall` 在 `kernel_syscall_exit` 之后、`shadow_safe_point` 在投递信号之后调用 `kernel_signal_park`，所以它的线程可以冻结和放行；`tests/windows/test_thread_stop.c`（Wine 下由 `tests/windows/run.sh` 运行）用真实的 Windows 线程验证：在 guest 代码里计算（经 kick 到安全点）、睡在 `windows_wait_interruptible`、睡在内核等待的线程都停下、冻结期间不动、放行后继续，第二次冻结照样停下，最后 `kernel_exec_end_threads` 用同一原语结束它们。

**进程捕获。** `kernel_snapshot_take(control, save, out)` 取锁、冻结并列出停下的线程，经 `KernelSnapshotSave.thread_state` 向宿主要每个线程的 TLS 和 `clear_child_tid`，然后写快照。返回时线程仍处于冻结状态，由 `kernel_snapshot_resume` 放行。Linux 在本进程完成写入、`fsync` 和改名。Windows 把字节交给控制管道，`snapshot-exit` 等客户端发布文件并确认后才结束源进程。

控制线程有自己的 `KernelTask`（不链入进程），它屏蔽全部信号，用 `read()` 读 FIFO 而不用 stdio：`fork` 前的 `fflush(NULL)` 会等待它正在读的 stdio 流。

没有引入新的系统调用，`core/syscall_table.c` 不需要改。

## 恢复的前提和拒绝

拍摄时拒绝：

- **其他进程。** 单进程快照的进程表里有本进程以外的活进程时拒绝："the instance has another process (pid N): a snapshot holds one process, alone"。实例里有别的进程（例如 shell 的后台子进程）时拍的是整会话快照（见"会话快照模型"）；成员在冻结之后才列出，所以拍摄者冻结前 fork 的子进程是成员而不会触发这条拒绝，剩下的是冻结之后从外面加进来的进程（`vmia exec`）。
- **`vfork` 子进程正在运行。**
- **宿主自己的 CPU。** guest 以 `host` 基线运行时拒绝，除非设置 `ELFRUN_SNAPSHOT_SAME_CPU=1`：此时快照只能在 CPU 特性不少于记录的机器上恢复。跨机器请用具名基线（`ELFRUN_CPU=x86-64-v2` 等）。
- Windows 上宿主文件的共享映射、不能保存的文件（见上）。
- **命名 FIFO。** 打开着的命名 FIFO（tmpfs 里的，和宿主目录里经标记文件转到实例 FIFO 的）不保存：它的队列可以被实例里别的进程从名字打开，单个进程的快照恢复不出它的另一端。拒绝时消息指明描述符。

恢复时检查：

- guest 架构和页大小相同。
- 记录的 CPU 模型能在这台机器上运行（`guest_cpu_model_check`，引擎能模拟的特性算作有）；指令集强制与否与记录相同。新 worker 照记录的 CPU 模型向 guest 展示 CPUID、auxv 和 `/proc/cpuinfo`。
- 挂载点种类和身份相同（`dir` 和只由 `dir` 组成的 `overlay` 可以换到别的宿主路径），cwd 存在，路径文件能重新打开。恢复的 worker 在 `/` 上没有 overlay 时报 "/ is not a file system of kind overlay here"。
- 快照有 DNS_MAP 一节时，这个 worker 的 fake-ip 地址池与记录的相同（同一个 DNS 设置：Linux worker 的 `ELFRUN_DNS`，Windows worker 的 `--dns`）。
- 每个映射都能回到原地址：`core/mm/mm.h` 的布局规则在所有宿主上相同，所以这一点在 Linux worker 上总是成立。Windows worker 的 guest 地址都在 arena（`MM_ARENA` 起）里，所以位置无关的程序（PIE、动态链接的程序和它的库）都能回到原地址，**固定地址的程序（`ET_EXEC`）不能**：Linux worker 把它放在低地址，Windows worker 把它放在别处再映射（`WindowsLoader.place_fixed`），恢复时报 "a mapping of the snapshot lies outside the guest's window"。

## 分享的快照：恢复读的是陌生人的字节

浏览器页面按链接分享会话（39-terminals.md 第 6.7 节），`vmia restore https://…` 读的是别人上传的快照。所以恢复的读者（`kernel_snapshot_restore`、`kernel_snapshot_restore_source`、`snapshot_inventory`、会话信封、LZ4 页）和它接着读的 rootfs 包（imagefs）都按不可信输入对待：

- **内存。** 在 Linux 上 guest 地址就是宿主地址（core/mm/mm.h），所以"写到 guest 内存"的一页如果落在恢复出的映射之外，就是写 worker 自己的内存。每个页段（`SNAPSHOT_PAGES`、`SNAPSHOT_PAGES_COMPRESSED`、`SNAPSHOT_PAGE_REF`、`SNAPSHOT_PACK_PAGES`，惰性恢复的扫描也一样）都必须整个落在此前恢复的一个映射里（`region_holds`）。曾经有一个回绕：起点在映射末尾之后时 `size - (start - region.start)` 下溢，任何长度都通过，快照能在它指定的地址写它指定的字节（54-fuzzing.md 第 4 节）。
- **检查。** 这些读者在 libFuzzer 下带 AddressSanitizer 和 UndefinedBehaviorSanitizer 跑（检查 F，`tests/fuzz/`，54-fuzzing.md）：快照、会话、LZ4、rootfs 包、tar/gzip/zstd、ELF、HTTP 响应。worker 本身不能带 AddressSanitizer（影子内存在 guest 的 arena 里），带 UndefinedBehaviorSanitizer 跑检查 L 的 guest（检查 K，`tests/ubsan/run.sh`）。
- **不是内存的问题。** 快照能让恢复方去取它指定的 URL：`SNAPSHOT_ROOT_SOURCE`（根包，只认摘要，见下"根从哪里来"）和 `SNAPSHOT_BASE_REF`（增量快照的基底，`snapshot_http_open_base_source`）。后者取的是任意 URL，恢复方的网络能到的地方（本机、内网）它都能让恢复方去请求。分享的快照应当只在恢复方愿意让它取 URL 时恢复；按来源限制 URL（例如只许与快照同源）还没有做。
- **恢复出的程序。** 快照里的寄存器和内存就是一个程序，它以恢复者的权限运行：Linux worker 不是安全边界（AGENTS.md）。恢复一个陌生人的快照等于运行陌生人的程序；上面这些检查保证的是"解析快照"这一步本身不被利用，不是之后的程序无害。

## 跨主机迁移

Linux x86-64 worker、Windows x64 worker 和 macOS 的 x86-64 worker（Rosetta，只编译过）写同一种快照，互相恢复。恢复的逻辑只有 core 的一份（`kernel_snapshot_restore`）；每个 worker 只提供宿主原语：在同一地址映射内存（`MmSpace`/`MmHost`，Windows 是 arena 里的 `windows/memory.c`）、用记录的寄存器建线程（`KernelSnapshotRestore.thread` 回调，然后 `x86_shadow_thread_restore`）、重新打开宿主文件（挂载表）、绑定标准流和建管道（宿主文件种类）。

**映射规则**（都在 core：`restore_mount` 和 `KernelSnapshotRestore.remap`）：

| 拍摄时 | 恢复时 | 怎样对上 |
| --- | --- | --- |
| 宿主目录挂载（`dir`，Linux 的 `ELFRUN_ROOT`，Windows 的 `--mount /GUEST=DIR`） | 新 worker 在同一 guest 路径挂的宿主目录 | 按 guest 路径对上，宿主路径来自命令行：`dir` 可重新绑定，记录的宿主路径只出现在错误信息里 |
| 根是 Linux 目录 | Windows 的 pack（`--rootfs`，imagefs） | 种类不同，要显式 `--remap /`（Linux 反过来用 `ELFRUN_SNAPSHOT_REMAP=/`）：此时只要那里有挂载，不比较种类和身份 |
| 根是 Windows pack | Windows 的 pack | 按镜像的 sha256 对上，不需要 remap |
| overlay，上层是宿主目录（Linux 的 `ELFRUN_ROOT_UPPER`） | Windows 的 `--rootfs PACK --rootfs-upper DIR` | overlay 可重新绑定（各层都是 `dir`），任何能保存的 overlay 都接受；上层目录要是拍摄时的那个（或副本） |
| overlay，Windows 上层是目录、下层是 pack | Windows 同样的 overlay | 身份含 pack 的 sha256，要求相同；到 Linux 要 `ELFRUN_SNAPSHOT_REMAP=/` |
| procfs、sysfs、devfs、`/etc` 身份文件 | 新 worker 自己的 | 总是相同 |

Windows worker 的根是宿主目录（`--mount /=DIR`）时没有 `/tmp` 的 tmpfs，和 Linux worker 一样由那个目录提供，路径和 Linux 上一致。两边都有 `/dev/shm` 的 tmpfs，名字相同，所以它的文件跟着快照过去（TMPFS 节）；Windows 的 `/tmp` 和根的 tmpfs（名字 `/tmp`、`/`）在 Linux worker 上没有同名的 tmpfs，恢复时拒绝。

**CPU。** 两个 worker 给恢复同样的宿主 CPU（`guest_cpu_host`）和同一个翻译器描述（`x86_isa_translator`）；core 检查记录的模型能否在这里运行（翻译器能模拟的特性算作有），并给出照记录持有的指令集（`KernelSnapshotRestore.isa`），worker 用 `x86_insn_policy_set_cpu` 装上，guest 看到的仍是记录的模型。跨主机请用具名基线（`--cpu=x86-64-v2`、`ELFRUN_CPU=x86-64-v2`）。

**guest 看到的 CPU 跟着 guest，不跟宿主。** 保证的是：指令集基线（具名基线的特性位：CPUID leaf 1、7、0xd、0x80000001 的特性位、XGETBV、AT_HWCAP 和 `/proc/cpuinfo` 的 flags，以及按基线执行或 SIGILL 的指令集）和 guest 看到的厂商（leaf 0 的厂商串、`/proc/cpuinfo` 的 vendor_id）在迁移后不变，家族、型号、步进（leaf 1 的 EAX，`GuestCpuModel.signature`，`/proc/cpuinfo` 的 cpu family、model、stepping）也不变；只有原生执行的指令里硬件没有定义的结果（未定义的标志位等，引擎不计算而交给 CPU 的）跟着新宿主。厂商和签名是建模型时 CPU 的（原生 worker：启动时的宿主；vmia.wasm：解释器自称的 GenuineIntel、Haswell 的 0x306c3），HEADER 记下，恢复的 worker 用记录的模型回答（`guest_cpu_x86_cpuid`：宿主是另一家时把 leaf 0 换成 guest 的，leaf 1 的 EAX 换成记录的签名）。引擎替 guest 计算的、按厂商不同的结果（x87 的 FOP/FIP/FDP 和 FCS/FDS、DPPS/DPPD 的 NaN、DAA 一族的未定义标志，37-ir.md 第 11.6 节）按 guest 的厂商，所以 AMD 上拍的 guest 到 Intel 宿主或 vmia.wasm 上仍按 AMD 的算，反过来也一样；32 位代码里段寄存器的 32 位 PUSH，IR（vmia.wasm、`--debug interp`）运行时按 guest 的厂商写槽，影子引擎在这个提交里仍照 Intel 写（37-ir.md 第 11.6 节）。按厂商分但还没分的（IR 的 66 前缀近跳转、`MOVSXD`、被取消的 x87 存储，照 Intel）列在 37-ir.md 第 11.8 节。不保证的：leaf 0 的最大叶号、leaf 1 的 EBX（APIC ID、CLFLUSH 行长、逻辑处理器数）、品牌串（0x80000002–4）、缓存和拓扑的叶（4、0xb、0x1f、0x8000001d 等）是新宿主的（vmia.wasm 的是它自己的固定值）；Hygon 记作 AMD，到别家宿主上 leaf 0 是 AuthenticAMD；Intel、AMD 以外的厂商（兆芯等）记作 Intel，到 AMD 宿主上是 GenuineIntel，留在原宿主上是它自己的。`--cpu host` 的 guest 只在同一台 CPU 上恢复（`--same-cpu`），什么都不换。第 2 版及更早的快照没有签名，恢复后看到的是新宿主的家族、型号、步进。检查：跨主机迁移矩阵（下面）里计数程序冻结前和恢复后各读一次，必须逐字相同。信号帧也跟随记录的模型：core 的 `restore_header` 对恢复的进程调用 `kernel_signal_set_cpu`，两个 worker 都不再按自己的 `--cpu`/`ELFRUN_CPU` 或宿主重设，所以拍摄时 guest 正在处理函数里（帧在栈上）也能在另一个宿主上经 `rt_sigreturn` 返回，之后新的信号帧也是同一布局（`tests/migrate/run.sh` 的 `*-signal`，x86-64-v3）。

**fake-ip 名字。** DNS_MAP 一节两边相同：恢复的 worker 要有同样的 DNS 设置（Linux 的 `ELFRUN_EGRESS`/`ELFRUN_DNS`，Windows 的 `--egress`/`--dns`），否则拒绝（`*-names`）。

**共享文件映射。** tmpfs 文件的共享映射（`/dev/shm` 的 `shm_open` 对象）跨宿主恢复成恢复出的文件的视图：Linux 上是 memfd 的映射，Windows 上是 section 的视图（`linux-to-windows-shm`、`windows-to-linux-shm`，同一个 guest 程序 `tests/linux/snapshot.c shm` 在 Linux 上是 `tests/linux/run.sh` 的 `*-snapshot-shm`）。宿主文件的共享映射由 Linux 和 macOS worker 按路径保存（见"内存"），只在同一台宿主的同一个文件上恢复；Windows 上这样的映射是文件 section 的视图，拍摄时拒绝（"only shared mappings of tmpfs files are saved"），guest 照常运行（`windows-shared-file`）。

**翻译。** 引擎的翻译不在快照里，也从来不在（快照的节里没有引擎或镜像的数据）。恢复的线程从记录的 RIP 起按需翻译，与新启动的进程相同（两个 worker 都是）。AOT 退役（05-engine.md"AOT 退役"）没有改动快照格式，旧快照照样恢复。

**时钟。** 见"时钟"一节：偏移按新宿主的单调时钟重算，跨宿主照样单调。

**pid 和 tid。** 进程表的每条记录照原编号放回；Windows worker 的线程以 guest tid 为宿主身份（`kernel_ptable_set_host`），主线程即使不是 tid 等于 pid 的那个也保留它的 tid。

**内存。** Windows 以 64 KiB 为分配粒度，恢复时一个映射可能从一个空闲粒度的中间开始（`windows/memory.c` 的 `reserve` 按粒度起点检查是否空闲）。恢复的栈不属于 `windows_mmap` 的保留列表（`windows_allocations_keep`），所以 `execve` 换程序时栈留下，新程序接着用，和正常启动的进程一样。

**浏览器页面推回。** 浏览器页面（`embed/web/`）的 Push Back 在页面里拍下终端上的登录 shell（`snapshotAsync`，`vmia.wasm` 的 `vmia_snapshot_take`），PUT 到 `serve.mjs` 的 `/cos/`，原生 `vmia restore --root rootfs.pack SNAP` 接着跑：变量、工作目录和终端（`/dev/pts/0`，PTY 按 `KERNEL_SNAPSHOT_FILE_PTY` 保存）都在。页面默认带 GPU（`?gpu` 缺省为 auto），所以有 GPU 驱动的挂载；它们是"随设备提供"的（见"挂载"），原生恢复方没有 GPU 也接得上。以前清单挂载没有快照钩子，带 GPU 的页面一律拍不了，而 Node（`node.mjs`，没有 `--gpu`）拍得了，这就是两者的差别。拍不了时 worker 不再把原因写进 guest 的终端，而是留给嵌入方：`vmia_snapshot_error` 导出 core 的原因，`vmia.mjs` 的 `snapshotError`，页面显示 "vmia: no snapshot: <原因>"，和原生 `vmia snapshot` 一样。Push Back 现在只在 `?push=URL` 时出现；读者用的是 Save：同一个快照下载成 `session.vmia-snap`，原生 `vmia restore session.vmia-snap` 不给 `--root` 就能接着跑（下面"根从哪里来"），Load 把它（或原生拍的）载回页面（39-terminals.md 第 6.5 节）。检查：check H（`tests/web/run.sh`、`tests/web/page.mjs` 的 push back 和 save，三个浏览器引擎，隔离和不隔离各一次）：拍、页面里的 shell 继续、原生恢复后继续，以及打开着驱动文件时按 core 的原因拒绝。原生恢复偶尔以 SIGSEGV 结束、没有输出（约 1/1500），是恢复的终端发的 SIGWINCH 化成的踢落在线程 attach 和恢复寄存器之间，引擎读了还没设好的状态（05-engine.md，"附着之后的踢"）；page.mjs 现在在原生恢复失败时报告结束它的信号。

### 根从哪里来

`vmia restore FILE` 不给 `--root` 时，命令行（`cli/restore_root.c`，所有宿主同一份）自己找快照要的根，`--root` 仍是显式的覆盖：

- **快照里记什么。** 根是 rootfs 包（单独的 imagefs，或私有 tmpfs 在上、包在下的 overlay）且按完整 SHA-256 记了身份时（`KERNEL_PACK_SHA256`、`KERNEL_PACK_PINNED_SHA256`；只记了索引的大包不行），根的 MOUNT 节后面再跟一个可选的 `SNAPSHOT_ROOT_SOURCE` 节：挂载点和一个 URL，说这个包发布在哪里。URL 来自 `--root-source URL`（`RunSpec.root_source`，`run` 和 `restore` 都收，只收 http:// 和 https://、可打印 ASCII、短于 1 KiB），`--root https://…` 时默认就是它；worker 打开包时放进 `KernelImageFs.source_url`，imagefs 的快照钩子写进 `KernelFsSnapshot.source`，overlay 把下层的转上来。这个节不是必需的：不认识它的读者（今天的每个恢复）跳过它，格式号不变。浏览器页面总是给 `--root-source`：页面自己的 `rootfs.pack` 的绝对 URL（`page.mjs`），所以 https://play.wisp.me 上存下的会话记的是 `https://play.wisp.me/rootfs.pack`。
- **恢复怎样找。** `snapshot_inventory` 读快照（本地文件，或 URL：用 range 请求读，和恢复读它一样），`snapshot_root_pack` 说根是不是这样的包、摘要是什么。是的话：先看 `$VMIA_HOME/packs/SHA256.pack`，在而且摘要对就用它（每次用前重算一遍摘要：8 MiB 的 Alpine 包几毫秒，改过的文件不用、重新取）；不在就从记下的 URL 取一次，边写边算 SHA-256，对上才改名成那个文件（`instance_file_begin`/`commit`：不会留下半个包），对不上就丢掉并报出服务器给的摘要。https:// 用一个 GET（`core/fetch/fetch.h`，跟随重定向，代理和信任的根按 34-fetch.md）；http:// 用 range 请求（`core/fetch/fetch.h` 的 range 会话，core 读明文 HTTP 的唯一途径），不怕明文：留下的东西只认摘要。包至多 1 GiB。然后就是 `--root PACK` 的恢复（只读的 imagefs 时加 `:ro`），并把 URL 当作这次的 `--root-source`，所以再拍的快照还记着它。
- **离线。** 包已在 `$VMIA_HOME/packs` 里时不需要网络。不在、又取不到（没有网络、服务器不在、给的不是这个包、快照没有记 URL）时，恢复不开始，退出 125，说出包的摘要、记下的 URL、取不到的原因和 `--root PACK`（或 `--root DIR --remap /`）的用法。根不是包（宿主目录、带上层目录的 overlay）的快照照旧：没有 `--root` 时由恢复报它缺什么。
- **为什么不把根放进快照。** 根是 Alpine 的 8 MiB，一个 shell 的快照约 1 MiB；每个快照都带一份根，下载和存储都翻几倍，而同一个页面存下的所有会话用的是同一个包。按摘要取、按摘要缓存，一台机器上只取一次，也不必相信服务器：给错了就是摘要不对。
- **没做的。** 发布的人要让旧的包在原 URL 上留着：页面重新部署换了 `rootfs.pack`，以前存下的会话就取不到它的根了（报"what it serves has SHA-256 …"）。按摘要命名发布（`rootfs/SHA256.pack`）可以解决，还没有做。`vmia preflight` 不看 `SNAPSHOT_ROOT_SOURCE`。Darwin 和 Windows 的 worker 打开包时还不设 `source_url`（它们恢复没有 `--root` 的快照的那一步在命令行里，是共用的；只是它们拍的快照不记 URL）。检查：check H（`tests/web/page.mjs` 的 save：页面存的会话在 `VMIA_HOME` 是空的原生 vmia 上不给 `--root` 恢复，从页面的服务器取 `rootfs.pack`，之后的恢复用缓存）；取不到、摘要不对、离线时的消息手工跑过（2026-12-14）。

**跨主机迁移矩阵（CI）。** `tests/migrate/across.py` 让一个正在运行的 guest 在不同机器之间搬：计数程序（`tests/matrix/counter.c`，在 rootfs pack 里）在一台主机上第 2 拍时被冻结（原生 vmia 用 `vmia snapshot --exit`，vmia.wasm 用 `tests/migrate/wasm_host.mjs`），在另一台主机上从第 3 拍接着数到 DONE。`suites.yml` 分三段跑六个方向：`windows-stage`（Linux runner）冻结 Linux 和 WebAssembly 的，并做 Linux↔WebAssembly 的四个恢复（含各自恢复自己的）；`windows`（Windows 真机）恢复这两个，再冻结自己的并自己恢复；`migrate-return`（Linux runner）用 Linux 和 WebAssembly 恢复 Windows 的。这替代了去掉 wine 后没了的检查 M 中 Linux↔Windows 的那部分（M 的其余用例：信号帧、fake-ip、`/dev/shm`、状态对象，仍只在 wine 下有，Windows 真机上还没跑）。macOS 不在矩阵里：没有 macOS runner，Mac 上仍用 `tests/matrix/cross_os_migrate.sh` 和 `wasm_cross_migrate.mjs` 手动跑。每个方向还检查 guest 看到的 CPU：计数程序（x86-64）在第 1 拍前和第 12 拍后各往 stderr 写一行 `cpu ...`（CPUID leaf 0 的厂商、leaf 1 的签名和它解出的家族、型号、步进、leaf 1、7、0x80000001 的特性位、`/proc/cpuinfo` 的 vendor_id），`/proc/cpuinfo` 与 CPUID 不符时退出 24，两行不同时退出 23；`across.py` 要求冻结方写的那行（它记在 `HOST.before` 里 stdout 的后面）和恢复方写的那行逐字相同，并在每行结果里写出保住的厂商和签名。计数程序的 stdout 仍只有 `tick N` 和 `DONE`：别的测试（`managed_handoff.py`、`handoff_soak.py` 等）逐行按位置读它，所以 CPU 的报告放在 stderr，不改命令行（恢复时也改不了），也不让每个读者去跳过它。不报告 CPU 的 `tests/migrate/vector_counter.c`（检查 V）用 `--no-cpu-report` 迁移。这几台机器跨厂商：Linux runner 是 AMD EPYC，vmia.wasm 自称 GenuineIntel，所以 Linux→WebAssembly、WebAssembly→Linux 两个方向在 CI 上就是 AMD↔Intel。本机能跑其中 Linux↔WebAssembly 的部分：`sh tests/migrate/across_stage.sh OUT --no-windows`，再按 `suites.yml` 的那一步调用 `across.py`。本机是 Intel，Linux↔WebAssembly 只是 Intel↔Intel；AMD 拍的快照在这里用临时改过的 worker（模型的厂商改成 AMD、签名改成 EPYC 的，不提交）冻结，再用未改的 Linux worker 和 vmia.wasm 恢复，跑过（2026-12-14）：冻结前是 `AuthenticAMD 00a00f11`（family 25），Intel 宿主上的 Linux worker（影子引擎把宿主的 GenuineIntel 换成 AuthenticAMD）和 vmia.wasm 恢复后都一样，`/proc/cpuinfo` 也是 AuthenticAMD。改之前同样做（只改厂商）：vmia.wasm 给的厂商已经是 AuthenticAMD，但签名变成解释器自己的 0x306c3，`/proc/cpuinfo` 的 vendor_id 总是 GenuineIntel；vmia.wasm 拍的到 Linux 上签名变成宿主的。本机的 Linux↔WebAssembly 六个方向都过。没有跑的：真 AMD 宿主上（CI 的 Linux runner 下一次跑 `windows-stage`）、Windows worker（只编译过，CI 的 `windows` 任务跑）、macOS 的 Rosetta worker（`darwin_guest_show_cpu`，只编译过）。

**哪些方向验证过：`tests/migrate/MATRIX.json`。** 每对宿主（按 guest 架构分组：x86-64、AArch64、wasm32）一格：CI 验证、手动验证、已知问题或未做，每格点名证明它的测试和作业；check A 的 `tests/migrate/test_migration_matrix.py` 核对这些测试还在，首页（51-release.md 第 4.3 节）从它画迁移表和迁移图。上面说 macOS 不在矩阵里，指的是 `across.py` 的矩阵：macOS 的恢复由 `suites.yml` 的 `macos-cross`（`tests/release/macos_cross.sh`，GitHub 托管的 macOS 15/26 和 Intel runner）验证，`MATRIX.json` 记着。加、移、删一个迁移测试时，在同一个提交里改它。

**演示**（`tests/migrate/run.sh` 自动做这些；`$S` 是一个工作目录，Wine 把 Linux 的 `/` 看成 `Z:\`）：

```sh
# Linux 上拍，Wine 下的 Windows worker 里继续：计数接着数，单调时钟不倒退，pid 和 tid 不变
zig cc -target x86_64-linux-musl -O1 -static -fPIE -pie tests/linux/snapshot.c -o $S/snapshot
ELFRUN_ENGINE=shadow ELFRUN_CPU=x86-64-v2 ELFRUN_CONTROL=$S/ctl elfrun-linux $S/snapshot counter 60 &
echo "snapshot-exit $S/c.snap" > $S/ctl
wine elfrun-engine-test.exe run --mount '/=Z:\' --restore "Z:$(echo $S/c.snap | tr / '\\')"

# 反过来：Windows worker 上拍，Linux worker 里继续
wine elfrun-engine-test.exe run --cpu=x86-64-v2 --control demo --mount '/=Z:\' 'Z:\...\snapshot' counter 60 &
wine elfrun-engine-test.exe control demo snapshot-exit 'Z:\...\w.snap'
elfrun-linux --restore $S/w.snap

# Alpine 的 busybox sh：Linux 上 overlay 根（目录上层），Windows 上同一个根的 pack 加同一个上层目录
ELFRUN_ENGINE=shadow ELFRUN_CPU=x86-64-v2 ELFRUN_CONTROL=$S/ctl ELFRUN_ROOT=$ALPINE ELFRUN_ROOT_UPPER=$S/upper \
    elfrun-linux /bin/busybox sh -c '...' &
echo "snapshot-exit $S/a.snap" > $S/ctl
python3 -c '...pack_rootfs...' $ALPINE $S/alpine.bin        # windows/build.py 的 pack_rootfs
wine elfrun-engine-test.exe run --rootfs 'Z:\...\alpine.bin' --rootfs-upper 'Z:\...\upper' --restore 'Z:\...\a.snap'
# 根是 Linux 目录、恢复到 pack 而不要上层：--rootfs 'Z:\...\alpine.bin' --remap /
```

`elfrun-engine-test.exe` 是不进 AppContainer 的构建（`windows/build_x86_64.sh --engine-test`），因为 Wine 没有 AppContainer；真实 Windows 上用 `elfrun.exe`，同样的参数。

**macOS 的 x86-64 worker（Rosetta）。** 与 Linux、Windows 的 x86-64 worker 写同一种快照、互相恢复（只编译过，见下面“验证”）。要它做到的三件事都是把它拉回共同的规则，而不是给它开特例：

- **布局。** 它原来把 guest 内存放在自己选的 512 MiB 窗口里（从 `MM_ARENA_PROGRAMS` 起第一个空着的 1 GiB 槽，再加一块“溢出区”和自己的 32 位区），地址每次启动都可能不同，也不是别的宿主会用的地址。现在它的 `MmSpace`（`host/darwin/memory_x86_64.c`）就是 `core/mm/mm.h` 的布局：窗口 `[0x10000, 共享区之前)`，arena 归 guest，arena 之下（dyld、Rosetta 的运行时、worker 的堆和栈）和之上是宿主共享的部分（`shared_high = MM_ARENA`、`shared_low = MM_ARENA_END`），core 在那里只占空洞、只拆 guest 自己的映射。宿主原语只剩三个：不覆盖任何东西的映射（先 `mach_vm_allocate(VM_FLAGS_FIXED)` 占住，有东西就是 EEXIST）、覆盖 guest 自己映射的映射、`munmap`。加载器（`program_x86_64.c`）改用 `kernel_image_load`，顺序与 Linux 相同：栈在 arena 顶（`darwin_x86_memory_map_stack`），PIE 在 `mm_program_hint`，解释器和 vDSO 自顶向下。`execve` 的新程序在旧程序拆掉之前建好（`DarwinGuestEngine.build`），所以它落在旧程序没占的位置，不是全新进程的位置；快照记的是实际地址，照样能放回。
- **宿主目录。** macOS 的根和卷原来记为 `darwin-dir`（身份 `dev:ino`，只有 `/tmp` 可重新绑定），跨宿主时种类对不上。现在三个宿主都记 `dir`、可重新绑定（`host/darwin/proxy_fs.c`，29-host-files.md 第 6 节），不留别名：旧的 `darwin-dir` 快照没有公开过，恢复时照实拒绝。打开的文件照旧逐个按 dev、ino 核对。`--remap` 在 macOS 上经 `WorkerSpec` 的 `remap=` 交给 worker（`DarwinGuestSettings.remap`），两个 macOS worker 的恢复都用它。
- **冻结。** 线程要能在不做系统调用的循环里停下。Darwin 的 x86-64 宿主原来只置引擎的请求（`x86_shadow_request_safe_point`），不改道，所以单线程的纯计算循环既收不到信号、也冻结不了（多线程时靠块入口的轮询）。现在宿主信号的处理函数把被打断的寄存器交给 `x86_shadow_steer`（`darwin_x86_shadow_interrupted`），与 Linux 相同：在块入口立即停下，块中间用 TF 单步到下一个块入口，单步的 `SIGTRAP`（`TRAP_TRACE`）回到 `x86_shadow_steer`。Rosetta 是否照实执行信号返回时设上的 TF 没有在 Mac 上确认过；不照做时，线程在下一次系统调用或多线程的轮询处停下。

拍摄经 `darwin_guest_serve_control`（`DarwinSnapshotEngine`：线程的 FS 基址和 `clear_child_tid`、`MmSpace`、brk，CPU 模型和指令集，`worker/darwin_x86_64.c`）；恢复（`restore_process`）先由 core 恢复内存、文件和进程表，再按记录的 CPU 启动引擎（`x86_insn_policy_set_cpu`），然后每个线程 `x86_shadow_thread_restore`，第一个线程由当前宿主线程运行，其余各起一个宿主线程，与 Windows x64 worker 的顺序相同。

**验证。** `tests/migrate/hosts.sh`：`prepare` 编出 guest 程序，`freeze` 在一台主机上拍（`counter`、`state`），`restore` 在另一台上恢复并检查输出，与宿主无关；检查 L 在本机两边都用 Linux worker 跑它。Mac 上的 Linux→Rosetta、Rosetta→Linux 和 Rosetta→Rosetta **没有运行过**。

**fork。** `windows/fork.c` 的 fork 本质上也是快照（父进程写匿名 section，子进程在同样的地址上重建），以后可以改用这里的流：写者和读者、寄存器编码、core 的文件种类（eventfd、timerfd、epoll、signalfd 今天在 fork 子进程里是关闭的，见 90-known-defects.md）、进程表一节。内存部分不能直接复用：fork 要共享或复制页，而不是写出内容。今天恢复的进程能 fork：子进程收到时钟偏移和 brk 起点（`ForkProcess`）。

**vDSO 的时钟页。** x86-64 的 vDSO（第 1 版起）的 `clock_gettime`、`gettimeofday`、`time`、`clock_getres` 读数据页，不进内核：页上是 guest 的 RDTSC 在翻译代码里读到的计数器（策略 run 且宿主 TSC 可信时是宿主 TSC，emulate 时是模拟的计数器，forbid 时页不开）和把它换成 guest 单调时间、实时时间的参数。worker 在 guest 的系统调用入口刷新它（`guest_vdso_clock_tick`，`core/task/vdso.h`），参数里含实例的时钟偏移。拍摄时 `kernel_snapshot_take` 先把页关掉（`enabled` 为 0，`guest_vdso_clock_suspend`）再写快照，所以快照里的页是关着的：不管哪个构建、哪个宿主恢复，guest 的时钟先走系统调用，得到按新宿主重算偏移的 guest 时间；本构建恢复时按 PROCESS 记下的基址和版本重新维护这一页（`guest_vdso_clock_attach`），在新宿主上测出计数器的速率后再打开。不认识的版本不维护，页一直关着。

## 从一个文件起许多实例（`--mappable`）

同一个程序要起很多份、而它自己要先预热（JIT 的程序，启动慢的程序）时，拍一次预热好的进程，之后每个实例都从这个文件恢复。没有常驻的模板进程：模板就是一个文件。

```
vmia run --name warm --cpu x86-64-v3 --root ROOT /bin/agent …   # 预热到要的状态
vmia snapshot --exit --mappable warm agent-1.2.snap
vmia restore --root ROOT agent-1.2.snap                          # 每个实例一次，各有自己的输出和网络
```

**格式。** `--mappable`（`KernelSnapshotSave.mappable`）不压缩，私有内存写成长的页段，每段前放一节可选的 `SNAPSHOT_PAGES_ALIGN`（36，内容是填充），使页段里的页从文件的页边界开始。别的都不变：旧的读者跳过这一节，照常复制。一段最多 4096 页，跨过不超过 16 页的零页，因为每段在宿主上是一个映射，宿主限制映射的个数。会话快照（多个进程）和 `s3://` 之类的目标不支持。

**恢复。** 前面有这一节、又落在私有映射里的页段，用 `MmHost.map` 从快照文件写时复制地映射（`KernelSnapshotRestore.pages_file`），不读也不复制。没写过的页是宿主页缓存里的同一份，所有实例共用，内存紧张时宿主可以直接丢掉；写过的页是各自的。宿主映射不了（它的页比 guest 的大）就照旧复制。

**guest 看到的仍是普通的私有内存。** 这样的区域带 `GUEST_SNAPSHOT_PAGES`（core/guest.h，只在本机有意义，不进快照），core/mm/mm.c 按它处理宿主对文件页做法不同的几处：

- 丢弃（`MADV_DONTNEED`、`MADV_FREE`）：宿主会让文件的字节回来，所以换上新的匿名内存。恢复出的私有文件映射也这样，和复制页的恢复相同（Linux 会读回原文件的内容，恢复的进程没有它；程序映像的 bss 在同一个区域里，读到的必须是零）。
- `mremap`：宿主会接着映射文件后面的字节，所以原地增长时在后面接新内存，要搬走时先变成自己的一份再搬。
- `MADV_WIPEONFORK`：宿主不接受文件映射，先变成自己的一份。复制期间 guest 的别的线程写同一段会丢失；程序在用一段内存之前才这样标记它。
- 再拍快照、`fork` 到另一个地址空间：没碰过的页也有内容，不能用宿主的"没碰过"判断。

**文件在用时不能改。** 截短它，正在用它的实例会收到 SIGBUS。`vmia snapshot` 写临时文件再改名，替换总是新文件。旧版本的文件在不再有新实例从它启动时就可以删：正在跑的实例还持有它，最后一个退出时宿主收回空间。

**模板里不能有的东西。** 每个实例都带着模板内存的一份，所以拍摄前不能有用户的数据和密钥。宿主目录上的 SQLite WAL 有共享映射，拍摄会拒绝，所以要在打开用户的会话之前拍。

**随机数。** 内核的随机数和 `MADV_WIPEONFORK` 的状态在恢复后是新的，但程序自己存着的种子和预取的随机字节不是，同一个文件起的实例会给出相同的值，密钥也一样。只有程序知道自己的状态在哪，所以 vmia 只告诉它"你是新的一份"：`/dev/sysgenid` 是一个 4 字节小端计数，快照恢复一次加一，在 guest 的任何线程运行之前。名字和用法取自 Linux 上提出过、没有合入的 sysgenid 驱动，AWS-LC（`crypto/ube/vm_ube_detect.c`）已经认它：映射一次，每次取随机数前比较。它是 devfs 可写部分里的一个 tmpfs 文件（core/fs/devfs.c `KERNEL_SYSGENID`），第一次有程序找它时才建，所以读、共享映射、随快照保存都是 tmpfs 的。和那个驱动不同，它是普通文件：没有 `poll`、确认和 ioctl，`read` 立即返回当前值。所有从快照恢复的实例都加一，不只是 `--mappable`。

程序分三种（2026-12-31 实测，每种从同一个文件起两个实例比较）：

- 不用做什么：每次向内核要随机数的、用 `MADV_WIPEONFORK` 的、认 `/dev/sysgenid` 的。Codex 0.180.0 的会话 id 和 TLS 握手的随机数在两个实例里不同。
- Node 22 要自己处理：它启动时就给 OpenSSL 播了种，之前没用过随机数也会重复，连 ECDH 私钥都相同。接到第一件工作之前比较 `/dev/sysgenid`，变了就：用一个小的原生模块调用 `RAND_poll()`（node 导出了自己的 OpenSSL；其他线程的生成器在下次取数前从它重新取种）；调用 128 次 `crypto.randomUUID()` 用完预取的；把 `Math.random` 换成取自 `crypto.getRandomValues` 的（V8 只播一次种）。这样做以后 `randomBytes`、`randomUUID`、ECDH、WebCrypto、`Math.random` 都不同。
- 别的程序：拍模板之前先按上面的办法比较两个实例。哈希表的种子也会相同，vmia 不处理。

**数字**（2026-12-31，4 核 x86-64，每实例是整机内存增量除以实例数）：

| 程序 | 方式 | 到可用 | 刚就绪 | 做了几次任务后 |
| --- | --- | --- | --- | --- |
| Codex 0.180.0，4 个，假模型 | `vmia run` | 0.34 s | 121 MB | 142 MB（5 轮） |
| | 普通快照恢复 | 1.05 s | 393 MB | 462 MB |
| | `--mappable` | 0.18 s | 68 MB | 140 MB |
| Node 22 预热 15 次转译，3 个 | `vmia run` | 4.7 s | 166 MB | 166 MB（6 次） |
| | 普通快照恢复 | 0.49 s | 261 MB | 298 MB |
| | `--mappable` | 0.04 s | 22 MB | 78 MB |

上表是每个实例各自翻译时测的。现在恢复的实例共用保留下来的翻译（27-shared-translations.md 第 17 节），恢复时也不再占满整个空的进程表（约 12 MB）。同一台机器同一天再测，每个实例的内存：

| 程序 | 各自翻译 | 共用翻译 |
|---|---|---|
| Codex，`--mappable`，4 个，5 轮后 | 145 MB | 80–82 MB |
| 同上，20 轮后 | 160 MB | 118 MB |
| Codex，`vmia run`，4 个，5 轮后 | 没有单独测 | 109 MB |

数量增加时每个实例的内存不变（2026-12-31，一台 4 核虚拟机，会话内存上限 13.4 GB，同一个 `--mappable` 文件，每个 Codex 至少跑过 5 轮，含分摊的共享部分）：

| 实例数 | 每个实例 | 空闲时整机 CPU | 同时各跑一轮，每轮 CPU |
|---|---|---|---|
| 50 | 69 MB | 0.13 核 | 0.28 s |
| 75 | 75 MB | 0.16 核 | 0.32 s |
| 100 | 78 MB | 0.20 核 | 0.32 s |
| 115 | 80 MB | 0.23 核 | 0.36 s |

150 个超过了上限。CPU 是整机的，包括假模型和驱动脚本。从 5 轮到 20 轮每个实例再涨约 25–37 MB：约 18 MB 是放在 `/dev/shm` 里的会话文件，约 14 MB 是 Codex 自己的堆，vmia 的部分涨不到 2 MB。

每轮的时间和 CPU 与各自翻译时一样（中位数约 0.22 秒，250 ms CPU）；起来后的第一轮从约 0.5 秒降到约 0.28 秒，到可用从约 0.2 秒降到约 0.1 秒。一个新模板要先恢复一次、跑一遍再结束，之后的实例才有翻译可用。

**和原地热迁移的关系**（47-hostfs-handoff.md）。共用的：停住所有线程、保存和重建线程、描述符、定时器这些节，以及这里的内存映射。不共用的：热迁移要把唯一的写权从旧进程交给新进程、保住还连着的外部连接和身份；从模板启动正好相反，要的是新的身份，也不带外部连接。

检查：`shadow-snapshot-mappable`、`shadow-snapshot-mappable-again`（tests/linux/snapshot_memory.c，也看映射着的 `/dev/sysgenid`），`tests/core/test_tmpfs.c` 的 `test_sysgenid`。Node 和 Codex 的比较是手工做的，不在检查里。没有测：AArch64 宿主，几千个实例同时跑，内存紧张时的表现。

## 兼容

快照要在 vmia 的版本之间保持可用。规则（从格式 1 起；格式 1 之前的流都只用于测试，不在承诺之内）：

1. **新读旧。** 较新的 vmia 恢复较旧的 vmia 写的任何格式 1 快照（同一主版本的任何次版本，每一节的任何旧版本）。反过来不承诺，但旧构建必须明确地拒绝，说出原因：更新的主版本、不认识的必需特性位、不认识的必需节、比它新的节版本或文件记录版本、不认识的编码（见"节目录"）。拒绝都发生在恢复开始之前，包括惰性恢复（块索引在开始前全部检查）。
2. **不存与构建相关的内存映像。** 每一节逐字段写，带版本。版本变化时，读者把旧形式升级成当前的，缺的东西取新进程在恢复它的 worker 上会得到的值（如进程表的升级规则）。不许把结构体的内存直接写进快照，也不许写依赖宿主的值（宿主指针、句柄、宿主 pid、宿主字节序、宿主路径、存储地址）。
3. **guest 看得到的接口冻结并带版本。** 快照把 guest 的内存原样带走，所以 guest 已经读到、存进自己内存的东西，恢复它的构建必须照样提供：
   - vDSO：页里的代码和符号（存根的位置、导出的函数）、数据页（`VdsoClockData`）的布局。快照保存的是写它的构建建的那一页，恢复的构建在同样的偏移找存根（`guest_vdso_trap`、`guest_vdso_arm64_sigreturn`）并写数据页（`guest_vdso_set_clock`、x86-64 的时钟维护者）。`core/task/vdso.c` 用静态断言钉住这些偏移。页带版本（`VDSO_VERSION`，`core/task/vdso.h` 列出各版本的含义）：数据页的 `version` 字（第 0 版是保留字，为 0），PROCESS 记下 worker 维护的页的基址和版本；恢复的构建只维护它认识的版本的页。第 1 版加了 x86-64 读数据页的快速时钟，代码放在存根之后（`X86_CLOCK_BYTES`），存根的位置不变；页在快照里是关着的（见"时钟"），所以旧构建恢复新快照时 guest 的时钟照样走存根。
   - auxv 的值：由记录的 CPU 模型和凭据决定（HEADER、进程表），恢复的构建照记录展示。
   - `/proc` 的格式：guest 可能已经解析过并缓存。
   - 信号帧：布局由记录的 CPU 模型决定（见"线程"）；寄存器记录自带格式号（x86-64 和 aarch64 都是格式 1）。
   改变这些接口中的任何一个，都要带版本，并让恢复的构建按快照记录的版本提供旧的。尚未冻结的部分列在 90-known-defects.md 的"快照：guest 看得到的接口"。
4. **什么改变升什么。**

   | 改变 | 做法 |
   | --- | --- |
   | 嵌套记录在末尾加字段 | 不升任何版本。旧读者读完自己认识的字段就停；新读者用 `snapshot_more` 判断后面的字段在不在，不在时取恢复它的 worker 上新进程会得到的值 |
   | 字段的含义、单位或顺序变了，中间插了字段，删了字段 | 升该节的版本（文件记录升 `KernelSnapshotFileKind.version`）；读者保留旧版本的分支 |
   | 新的节，旧读者没有它也能正确恢复（如 PREFETCH 这样的提示） | 不带 `REQUIRED`，不升版本 |
   | 新的节，旧读者没有它会恢复错 | 带 `REQUIRED` |
   | 前言或目录条目在末尾加字段、新的兼容特性位、新的编码 | 升次版本。读者按 `preamble_length`、`directory_entry_size` 跳过不认识的字段 |
   | 旧读者必须懂才能读的容器层特性（外部块、加密） | 新的必需特性位，升次版本 |
   | 旧读者连目录都会读错：前言已有字段的含义、目录的位置规则、校验和的算法 | 升主版本。新读者照样读旧主版本，除非用户明确决定放弃（像格式 1 放弃旧流那样） |

   节的种类、文件种类、编码、特性位、标志位、权限位、状态值的编号都写进了快照，永不重编号、永不复用。
5. **页大小是 guest ABI 的常量，随 guest 的指令集，不随宿主。** x86-64 guest 是 4 KiB（Linux x86-64 只有这一种，程序普遍写死 4096），aarch64 guest 是 16 KiB（Linux arm64 允许 4K、16K、64K；选 16K 是因为每个宿主都给得出）。值在 `GuestAbi.page_size`（`abi/*/signal_frame.c`），每个 worker 照抄给 `GuestMemory.page_size`，HEADER 记下它，恢复时不同就拒绝。
   - 宿主能不能运行某种 guest，只看它的页能否拼成 guest 的页（`guest_abi_check_host_page`：宿主页整除 guest 页，每个 guest 页由整数个宿主页组成，一起映射、取消和改权限）。所以快照能去的地方由 guest 决定：aarch64 guest（16K）在 4K 和 16K 的宿主上都能恢复；x86-64 guest（4K）在 16K 宿主（Apple Silicon）上不行。
   - 将来跨指令集翻译要在 16K 宿主上运行 x86-64 guest，必须在软件里给出 4 KiB 的语义（一个宿主页里权限不同的几个 guest 页由翻译器处理），而不是改 guest 的页大小。
   - 将来某个后端（例如虚拟化后端）能给同一指令集另一种页大小时，那是另一种 guest ABI：页大小照样写进 HEADER，恢复它的宿主给不出就拒绝。任何构建都不许在恢复时悄悄换页大小。
6. **测试。** check_build 的 R 项运行[旧格式拒绝测试](#旧格式拒绝测试)。跨版本的文件记录：`tests/linux/run.sh` 的 `shadow-snapshot-listing` 在包根下把一个读到中途（24 项）的 overlay 目录拍下、恢复、读完，每个名字恰好一次；设了 `VMIA_PREVIOUS`（一个旧构建的 `vmia`，如 77d2a6b9b）时，`shadow-snapshot-listing-previous-{2,24,60}` 用它拍、用本构建恢复（2 和读完时接着读完，24 时拒绝），`shadow-snapshot-listing-to-previous` 反过来（旧构建拒绝）；没设时说跳过。`tests/core/test_overlayfs.c` 的 `test_position_of_entry` 核对序号换 cookie 的正好与拒绝。

改一节的格式时：在 `core/snapshot/snapshot.c` 的 `sections[]` 里升它的版本，读者保留旧版本的分支，`tests/core` 里加旧形式的读取测试，并为退役流版本添加合成的拒绝测试。改一种文件记录时同样升 `KernelSnapshotFileKind.version`。改容器层（前言、目录、块索引、编码）时同样加合成样本，并在 `tests/core/test_snapshot_format.c` 里加旧形式的读取测试。

## 迁移到格式 1 的原始草案

本节保留原布局提案的工作量估算。当前的迁移以 [会话快照模型](#会话快照模型) 为准，原草案中的黄金快照已由合成版本头取代。

**删掉。** 旧流的写者和读者（`core/snapshot/snapshot.c` 的流部分、`shared_run_end` 在流上向前看的做法改成在 REGIONS 的记录上看）；进程表第 0 版的两种内存布局和它们的升级（`core/snapshot/snapshot_process_table.c` 的表版本 2、3，`tests/core/test_snapshot_process_table.c` 的相应测试）；HEADER 第 0 版（固定 6 个特性字）；所有"末尾增长、旧记录没有就读作 0"的分支（REGION 的种类、PROCESS 的 vDSO 字段），在格式 1 里它们都是记录的必有字段；`tests/snapshot-compat` 的 11 个条目；`add.sh` 只为旧构建存在的选项（`--expect-user`、`--guest`、`--expected-by`）。进程表的升级规则（凭据取 `--user` 的）随表版本 2 一起删掉，`run.sh` 的 `--user 4242:4242` 保留：格式 1 的快照都带凭据，恢复后显示自己的身份，这仍然检查 worker 的 `--user` 不改变它们。

**重新生成黄金快照**（格式 1 第一个构建写）：`linux-counter`、`linux-state`、`linux-names`、`linux-shm`、`windows-counter`、`windows-state`，各由 Linux worker 和 Wine 下的 Windows worker 恢复，共 12 次。R 的机制不变。从格式 1 起"条目只加不改"重新生效。

**改的代码**（行数是估计）：

| 文件 | 改什么 | 约 |
| --- | --- | --- |
| `core/snapshot_format.{h,c}`（新） | 前言、目录、节的缓冲和哈希、块索引的编码和检查、`SnapshotSink`、`SnapshotSource`、两次读出头部 | +700 |
| `core/snapshot.{h,c}` | 节改成"条数加嵌套记录"；保存先写元数据、扫内存、再写块；恢复按依赖顺序读各节；删旧流 | −500 +600 |
| `core/snapshot_memory.c`（新） | 切块、扫描、写块、急切填块 | +350 |
| `core/snapshot_lazy.{h,c}`（新） | 缺块表、填块服务、预取和后台取 | +450 |
| `core/snapshot_process_table.{h,c}` | 删第 0 版 | −200 |
| `core/fs/tmpfs.{h,c}` | 文件内容改成空间的块 | ±150 |
| `core/guest.h`、`core/mm/guest_memory.c`、`core/mm/mm.c` | `guest_memory_ready`；`munmap`/`mremap`/`madvise`/`fork`/`execve` 处理缺块 | +120 |
| `linux/worker.c`、`linux/memory.c`、`linux/shadow.c` | 文件的 sink（`pwrite` 头部）和 source；userfaultfd 和 `PROT_NONE` 后备；`on_fault` 先问缺块表 | +400 |
| `windows/snapshot.c`、`windows/control.{h,c}`、`windows/memory.c`、`windows/worker.c`、`windows/aarch64_worker.c` | source/sink；`CONTROL_HEAD` 帧；`PAGE_NOACCESS`、停线程填块；异常处理先问缺块表 | +350 |
| 压缩编码（若采用，见"待定问题"） | 第三方库和编码 1 | 外加库 |
| `tests/core/test_snapshot.c`、`test_snapshot_format.c`（新）、`test_snapshot_process_table.c` | 前言和目录的往返、跳过不认识的可选节、拒绝必需节/新主版本/新节版本/未知特性位/未知编码、接受新次版本和加长的前言与条目、校验和与块哈希不对、截断、块索引的各种越界和重叠；删第 0 版测试 | +500 −150 |
| `tests/linux`、`tests/windows` | 惰性恢复：一个计数请求、可注入延迟和损坏的 source（环境变量打开），检查只取了需要的块、损坏时的消息；`fork` 前取全 | +200 |
| `tests/snapshot-compat/*` | 删 11 个条目，加 6 个；`add.sh` 去掉旧选项 | |
| `refactor/11-snapshot.md` | 实现后把"格式 1"的"设计"改成现状，删掉指向旧流的说明 | |

**次序**（每个提交都让 check_build 通过；另一位正在改恢复代码，下面从它合入之后开始）：

1. `core/snapshot_format.{h,c}` 和它的单元测试，还没有人用。
2. 保存和恢复改用格式 1：元数据节、块（不压缩）、tmpfs 内容进块、急切恢复、完整性检查；Linux 和 Windows 的 sink（`pwrite`、`CONTROL_HEAD`）和本地文件的 source。删旧流的读者、进程表第 0 版和 11 个黄金快照（这时 R 没有条目，照样通过）。
3. 用格式 1 生成 6 个黄金快照，更新本文的"黄金快照"。
4. 恢复只经 `SnapshotSource` 的范围读：两次读出头部，块按范围读、合并相邻块、并行取。
5. 缺块表、`guest_memory_ready` 和 `core/mm/mm.c` 的配合；用"计数和注入"的 source 测试（先在急切恢复的路径上跑，表总是空的）。
6. Linux 的 userfaultfd。
7. Linux 的 `PROT_NONE` 后备和 `on_fault` 的钩子；宿主调用点的检查模式，找全 `guest_memory_ready` 的调用点。
8. Windows x64 的惰性恢复；然后 Windows ARM64。
9. PREFETCH 和后台取。
10. 压缩编码（定了之后）：新编码、黄金快照加一个压缩的条目。
11. 对象存储的 source 和分段上传的 sink（定了之后）。

## 待定问题

1. **哪些对象存储，谁去取。** COS 和 S3 之外还要哪些（GCS、Azure Blob、自建 MinIO）？取和传由谁做：worker 自己（Linux worker 可以联网，但 Windows worker 在 AppContainer 里不能），还是启动器（`elfrun`，不在沙箱里，经管道给 worker 提供范围读，和今天客户端写快照的方向相反），还是外部程序给预签名的 URL？凭据怎么给？我的建议：core 只认 `SnapshotSource`/`SnapshotSink`，HTTP 和凭据放在启动器或单独的工具里。
2. **压缩编码。** 要不要压缩、用哪个：zstd（低级别，压缩比好，解压每秒 1 GB 以上，库大，要放进仓库，压缩器和解压器都要）；LZ4（单个文件、很小、压缩极快，压缩比低一些）；或者 1.0 先不压缩（块已经跳过全零和没碰过的页，对象存储那一侧还可以用传输压缩）。拍摄时 guest 是冻结的，压缩的速度直接是冻结的时间。我倾向于 zstd 的低级别并放进仓库，但在你决定之前先实现"不压缩"，编码字段从第一天就在。
3. **静态加密。** 存储一侧的加密（COS/S3 的 SSE、KMS）对范围读透明，不影响格式；客户端加密（每块 AES-GCM）要成为必需特性位，并且除非用收敛加密，否则跨快照去重就没有了。需要哪一种？
4. **签名。** 要不要证明快照是谁拍的？前言的校验和就是整个快照的哈希，签它即可；签名放在快照之外（对象的元数据或旁边的对象）。
5. **冻结时间。** 拍摄期间 guest 一直冻结：读内存、SHA-256、压缩都在其中。可以用几个线程并行做块的哈希和压缩；更快的 SHA-256（x86 的 SHA 扩展、ARMv8 的 SHA2 指令）。GB 级的 guest 需要多短的冻结？如果要求很短，就需要写时复制（先把内存设成只读、放线程运行、边写边处理写故障），这超出格式 1 的范围。
6. **惰性恢复的默认值。** 从对象存储恢复默认惰性加后台取全部，本地文件默认急切——这样对吗？是否需要"只按需取"（短命进程）？存储不可达时结束实例之前重试多久？
7. **块的大小。** 256 KiB 是推测，取决于你们的存储的往返时间和典型的访问模式；格式允许 64 KiB 到 16 MiB，改它不需要新版本。
8. **外部块和差量快照** 什么时候需要（多少个快照共用同一程序或根文件系统）？这决定要不要在 1.0 之后很快实现"内容寻址"的扩展点。

## 旧格式拒绝测试

旧的 11 份 Linux 和 Windows 样本都使用相同的 `VMIASNAP` 第 1 版流头。当前格式是第 2 版。
`snapshot_session_read_source` 先读 32 字节，`snapshot_reader_init` 从前 16 字节识别魔数和版本。
版本不支持时，在解析节和恢复进程之前返回 `-LINUX_ENOTSUP`。Linux worker 保留这个错误的含义，
区分版本不支持和流损坏。

`tests/snapshot-compat/run.sh --linux W [--windows W] OUT` 在输出目录里合成 16 字节旧流头和
16 字节节头，只包含固定常量。测试要求返回 125、报告格式不支持、guest 输出为空。
检查 R 复用检查 M 构建的 worker。完整恢复与跨宿主迁移仍由当前版本的测试在运行时生成数据。

真实快照包含进程内存，可能留有凭据、环境变量及宿主路径。不要从真实运行环境采集快照入库。
要增加拒绝用例，只在临时目录合成触发目标校验所需的最小数据；节版本变化用
`tests/core/test_snapshot.c` 的流级测试覆盖。发行预检会检查源码树中的原始或 gzip 压缩快照。

这项检查只代表当前工作树。准备提交后可用下面的命令检查暂存区的全部内容。
准备公开时，另用完整克隆检查拟公开分支和每个标签的可达历史。把示例中的引用换成实际清单。

```sh
python3 tests/release/check_snapshot_refs.py --index
python3 tests/release/check_snapshot_refs.py --history refs/heads/main refs/tags/v1.0.0
```

检查按 Git 对象去重，读取原始或 gzip 解压后的前 8 字节，只报告可疑对象的短 ID 和数量。
历史模式拒绝浅克隆，缺失对象会导致检查失败。检查不改暂存区或历史，不验证凭据有效性，
也不识别其他容器内嵌的快照。历史模式只在准备公开时单独运行，不在日常浅克隆 CI 中执行。

## aarch64

aarch64 guest 用同一种流（`GuestAbi.context_encode` 的 aarch64 记录：x0..x30、sp、pc、NZCV、FPCR、FPSR、v0..v31），拍摄、恢复和冻结走与 x86-64 相同的 core 路径。各层：

**引擎。** guest pc 不在线程状态里，只有一个主人：跳板把它作为参数交给 C（异步信号、系统调用、陷入），C 返回要继续的 pc。`engine/shadow/aarch64.h` 提供：

- `aarch64_shadow_thread_restore`：把一个线程记录解码进 `AArch64ThreadState`（虚拟化的 x18、x26..x28 在 `virt_x`，其余在 `saved_*`），给出继续的 pc，设 TLS。对应 x86 的 `x86_shadow_thread_restore`。
- 安全点：`aarch64_shadow_handle_async_signal` 把寄存器交给 `AArch64ShadowHost.safe_point`，两个 aarch64 worker 都在那里调用 core 的 `kernel_thread_safe_point`：在 `KSYS_LOCK_SIGNAL` 下投递信号，再 `kernel_signal_park`，寄存器在 `task->regs` 里，所以冻结时线程停在这里。

**安全点和 kick。** 复用异步信号的机制：把线程的宿主 pc 改到 `aarch64_shadow_async_signal_trampoline`，`FN_TRAP_ARG` 设为 guest pc。只在宿主 pc 恰好是某条 guest 指令翻译的起点时改道（`arch/aarch64/shadow_emit.c` 的 `aarch64_shadow_guest_pc_exact`，在页的 `offset_map` 上二分），否则让线程再跑一会儿再试，所以 guest 状态总是完整的。macOS 在信号处理函数里改道（`interrupt_guest`）；Windows ARM64 的 `kick_thread` 用 `SuspendThread`、`GetThreadContext`、`SetThreadContext`、`ResumeThread`，与 x64 的 `kick_thread` 相同的骨架，pc 不在翻译中时最多重试 200 次，不在代码区里则不改道（线程在宿主调用里，会在系统调用退出处停下）。

**锁。** 每个 worker 都用 core 的锁（`core/event/kernel_lock.h`）。冻结者持有 FD 和 SIGNAL 类的锁，等线程停下时经 `kernel_block_begin` 放开（`HostThread.wait_signal`），否则停在系统调用退出处或安全点的线程永远拿不到锁。两个 aarch64 worker 原来自己加锁（`KERNEL_LOCKS_HOST`，为此有过 `KernelLocks.host` 和 `kernel_lock_host`），迁到 core 的锁以后这个模式删了（06-hosts.md "Darwin 的锁"、6.5）。

**Windows ARM64 worker。** 现在有线程表（`KernelProcess.tasks`，clone 时 `kernel_task_link`，线程结束时 `kernel_task_unlink`）、`HostThread.interrupt`（`windows_threads_set_kick(kick_thread)`）、系统调用退出处的停驻、控制通道（`--control`）和 `--restore`。进程级的拍摄和恢复与 x64 worker 共用 `windows/snapshot.c`：`windows_snapshot_control`（控制线程、`take_snapshot`、`snapshot-exit`）和 `windows_snapshot_restore`（映射文件、宿主 CPU、`kernel_snapshot_restore`、brk、栈、程序路径）。两个 worker 只各自提供线程的建立（`restore_thread` 调用各自引擎的 `*_thread_restore`）和翻译器描述（`x86_isa_translator`、`aarch64_isa_translator`）。（后来：ARM64 与 x64 合成同一个 Windows worker，`host/win32/guest.c`，见 06-hosts.md 6.5；它有了实例和进程表，拍摄、恢复和经快照的 fork 都是那一份代码，引擎适配层只给线程寄存器。）从低地址窗口运行的固定地址程序（`fixed_bias`）不能恢复，拒绝。

**macOS worker。** 安全点和系统调用退出处的停驻已经接上（同一个 `kernel_thread_safe_point`），但还没有控制通道和 `--restore`：guest 内存不在 `core/mm/mm.h` 的 `MmSpace` 上（由宿主选地址），跨宿主恢复回不到原地址；入口要改 `macos/worker.c`。见“尚缺”。

**测试。**

| 测试 | 内容 |
| --- | --- |
| `tests/core/snapshot_freeze.h`，`test_snapshot_freeze_x86_64.c`、`test_snapshot_freeze_aarch64.c` | 同一个场景，按架构编译两次：core 的锁，三个线程在“guest 代码”里跑，在 SIGNAL 类的锁下停住（aarch64 经 `aarch64_shadow_kernel_lock`），控制线程拿 SIGNAL 类、经 `kernel_signal_freeze` 冻结，检查每个线程停住、寄存器经线程记录往返不变、冻结期间不动、放行后继续，再冻结一次。aarch64 版本让线程停在 `aarch64_shadow_safe_point`，并让记录经 `aarch64_shadow_thread_restore` 进出引擎状态，逐字节相同；还检查损坏的记录被拒绝 |
| `tests/arch/aarch64/guest_safe_point.c`（qemu） | 真正翻译的 guest 循环被 `SIGALRM` 打断，经 `aarch64_shadow_guest_pc_exact` 改道到异步信号跳板；检查安全点处寄存器完整、在那里改的寄存器生效、循环之后照常走到 `svc` |
| `tests/arch/aarch64/test_insn_isa.c` | CPU 模型和翻译器检查（已有） |

**未在真机上验证。** Windows ARM64 和 macOS 上的运行时行为都只经过编译（check_build 的 B、D、G、H）：ARM64 上的 `SuspendThread`/`SetThreadContext` 改道、控制通道和 `--restore`、macOS 的信号改道和停驻、aarch64 guest 在 Windows ARM64 和 macOS 之间的迁移（macOS 一侧尚未接入）。x86-64 一侧（`tests/linux` 的 snapshot、`tests/migrate`）照旧通过。

## 尚缺

- **不认 `/dev/sysgenid` 的程序仍会重复随机数**（"从一个文件起许多实例"）：Node 要在模板的脚本里自己处理。
- **恢复的实例起的新程序不共享翻译**：经 zygote 起的程序（posix_spawn、exec 换到干净的 worker）自己翻译；多个进程的会话快照也不共享。

| 缺口 | 现状 |
| --- | --- |
| 多进程 | Linux worker 把实例的进程一起保存和恢复（会话快照，最多 `SNAPSHOT_SESSION_LIMIT` 个，见下面的"Linux 多进程暂存"；检查 L 的 `snapshot-processes`：shell 和它等待的子进程从原处接着跑）；其他 worker 上没有在这里验证 |
| 相对睡眠和超时 | `nanosleep`、`poll`/`epoll_wait` 的超时被冻结打断后按原时长重新开始 |
| CPU 时间时钟 | `CLOCK_PROCESS_CPUTIME_ID`、`CLOCK_THREAD_CPUTIME_ID` 恢复后从零开始 |
| 原生 RDTSC | 只有模拟的 RDTSC 跟随 guest 时钟；在宿主上原生执行的 RDTSC 不受偏移影响 |
| tmpfs | 整棵树和内容都进快照（TMPFS 节），只能恢复进空的同名 tmpfs；只映射着、已关闭并删除的文件找不到，拍摄失败；FIFO 的管道内容、socket 节点上的连接不保存（见 90-known-defects.md 的 tmpfs 各行） |
| overlay 的上层 | 不随快照保存，恢复的 worker 要拿到同一个上层目录（或它的副本）；拍摄后上层再被改动，恢复的进程看到的是改动后的内容 |
| 宿主管道的内容 | Linux 用 `tee()`，Windows 用 `PeekNamedPipe`；macOS 没有 |
| 文件映射 | 宿主文件的共享映射拒绝（tmpfs 文件的共享映射保存）；私有文件映射恢复成匿名内存（之后 `/proc/self/maps` 不再显示文件名） |
| 没有钩子的文件 | procfs 的目录列表、没有钩子的设备：拍摄失败，错误信息给出 fd 号和名字 |
| loopback 上的连接和监听 | 都变成 CLOSED；监听的端口要 guest 自己重新绑定 |
| 进程内管道 | PIPE 记录用于实例共享匿名管道，进程内管道暂未接入快照 |
| 其他线程状态 | 进程的定时器（`setitimer`、POSIX 定时器，31-timers.md）不保存（robust list 的头在进程表里，随表保存和恢复）；资源限制随进程表恢复（第 13 版：进程设过的每个限制，软、硬；`RLIMIT_NOFILE` 截到恢复者的调用者的硬限制，见上文）；凭据在进程表里，随表恢复 |
| aarch64 的共享翻译层 | 两个 aarch64 worker 的引擎核心各有一份，与 x86 的对照和共享计划见 16-shared-translation-layer.md |
| 其他 worker | Linux x86-64、Windows x64 影子 worker 和 macOS 的 x86-64 worker（只编译过）互相迁移；Windows ARM64 worker 能拍和恢复（见“aarch64”，未在真机验证），固定地址程序除外；macOS worker 只有安全点和停驻，没有控制通道和 `--restore`，guest 内存要先改到 `core/mm/mm.h` 的 `MmSpace` 上（`macos/fixed_native.c`、`macos/worker.c`）才能与 Windows ARM64 互相迁移；静态配置的 x64 worker（非影子引擎）不能拍也不能恢复：它的线程在 guest 代码里时停不下来，也不能从任意指令开始 |
| Windows：固定地址程序 | `ET_EXEC` 的映射在 arena 之外，恢复被拒绝；用 PIE |
| Windows：共享映射 | 共享匿名映射恢复成页文件 section 的视图；Linux 上 `MAP_FIXED` 放进共享映射粒度里的私有映射在 Windows 上放不下，恢复失败（见"内存"） |
| Windows：恢复后的库列表 | 恢复的镜像没有"整体映射的库"列表（`WindowsImage.mapped`）：库的页都是匿名内存。拍摄时正在 `dlopen` 中途（已整体映射、还没逐段 `MAP_FIXED`）的库，恢复后的逐段映射找不到它，`dlopen` 失败 |
| Windows：宿主目录里的名字 | Windows 的 `dir_fs` 把 Windows 文件系统不能原样存放的 guest 名字编码后再用（`core/fs/namecodec.h`：大写字母、保留字符、设备名等），而 Linux 的目录照原样存放。所以 Linux 上以宿主目录为根时用大写名字建的文件、目录（如 check_build 的输出目录 `OUT/M`），迁到 Windows worker 后在同一 guest 路径上找不到（`ENOENT`），反之亦然；恢复时 cwd 或打开的路径文件在这样的路径下则恢复失败。只用小写 ASCII 名字的路径两边相同（`tests/migrate/run.sh` 把 guest 按路径找的文件放在 `/tmp/vmia-migrate-PID`）；pack（imagefs）里的文件两边相同 |
| Windows：符号链接 | Windows 的 `dir_fs` 没有符号链接：以宿主目录为根时，经符号链接的路径（如 Alpine 的 `/bin/sh`）打不开，用 pack 或 `/bin/busybox` |

### Darwin 可选快照能力与 Linux 多进程暂存

共享快照代码通过 `DarwinSnapshotOps` 使用 Darwin 进程编解码和 dyld cache 重定位。
选择 `abi-darwin` 的 worker 在保存、恢复时提供这组操作。没有该能力的 worker
在遇到相应进程状态或重定位区间时返回 ENOTSUP。流格式保持不变。

POSIX 多进程采集由每个 peer 创建可寻址的私有流，再将描述符交给 broker。
这个流是宿主内存对象（`core/host_memory.h`，和 guest 的 tmpfs 文件同一个原语，
`host/posix/snapshot_session.c` 的 `peer_stream`）：Linux 上是匿名 memfd，macOS 上是
去掉名字的 `/tmp/vmia-tmpfs.*`，那是 worker 的 Seatbelt 配置（`host/darwin/sandbox.c`）
唯一放行创建文件的地方。以前 Darwin 用 `tmpfile()`，它建 `/tmp/tmp.*`，被 Seatbelt 拒绝
（`EPERM`）：Intel Mac 上 x86-64 实例带 peer 的快照因此失败（`cannot open peer snapshot
stream: Operation not permitted`，`tests/release/macos_cross.sh` 的
"x86-64 snapshot and restore on this Mac"）。修正只在 Linux 上运行过、在 macOS 上编译过；
Mac 上由 `macos-cross` 的 Intel runner 确认。
Linux 验证入口为 `tests/snapshot-lazy/run_linux_qemu.sh`。

### Darwin 上恢复的子进程的结束

Darwin 上 fork 出的进程的结束由监管进程证实、由父进程的 worker 导入表里
（`host/darwin/instance_shared.c` 的 `darwin_instance_shared_import`）；父 worker 的 kqueue
看着它的宿主子进程，一个结束就敲 relay，relay 导入，表唤醒父进程的 `wait`。会话快照恢复出的
其他成员由监管进程启动，不是父 worker 的宿主子进程，原来没有事件告诉父 worker：只有 relay
每次被敲或定时醒来（最长 250 ms，`service_instance`）时的扫描导入它们的结束，而这个扫描
用 guest 的单调时钟限频（`child_rescan_ns`，两次之间至少 1 ms）。恢复把 guest 时钟的偏移设成快照里的
guest 时间减本机的单调时间，relay 在恢复之前记下的下次扫描时间就落到了恢复后的 guest 时间之后
很远：`vmia.wasm` 取的快照 guest 时间约 1 秒，Mac 开机已久，`macos_cross.sh` 里 shell 的 `wait4`
等恢复出来的 `sleep 0.1` 等了 154–220 秒（90-known-defects.md）。

现在：限频是宿主自己的事，用宿主时钟（`host_clock_monotonic_ns`），不随 guest 时钟的偏移变化；
每个恢复的进程在恢复结束时（`darwin_guest_checkpoint_restored`）找出表里父进程是自己、宿主进程
是别的的子进程，把它们的宿主进程也加到 kqueue 上（`NOTE_EXIT`，不当作自己的宿主子进程回收），
并让 relay 从此扫描子进程（`has_spawned_children`）：它们结束时和 fork 的子进程一样由事件敲
relay。登记时已经结束的（`ESRCH`）立刻敲一次。宿主拒绝登记时（例如沙箱不让看别的进程；没有在
Mac 上验证过会不会）退回到 relay 的下一次扫描。这些只编译过（check B、G），由 macOS CI 的
`tests/release/macos_cross.sh` 确认：它的 `restore_from` 在任何一行输出（第一行从开始算）隔
30 秒以上时失败，只有靠超时而不是事件醒来的等待才会这么久。Linux 不受影响：恢复的成员结束时
自己报告（`kernel_process_exit`），被杀的由 broker 回收后报告。

## 编程 Agent 的执行连续性

`examples/coding-agent/run.py` 在 Linux x86-64 上用宿主 CPython 运行一份独立的
运费修复任务，记录原生事件顺序和补丁字节。每次执行在进程内生成会话标识，
只在起止事件中输出。快照前后标识必须一致，拼接的事件必须与原生结果相符，
写入补丁的事件只能出现一次。回归测试在候选代码上运行，不依赖外部模型。

文件路径在提案完成、尚未批准时执行 `snapshot --exit`，确认源退出且代码未改，
再放行并恢复。迁移路径在补丁写入且首批订单校验完成后截取运行中的解释器，
等回环 TCP 页服务器就绪、源退出，目标用 `restore --lazy` 完成剩余计算。
两端使用相同的只读 Python 根和可写临时工作区。快照不代替文件同步。

检查 L 和 Linux x86-64 发布包预检运行这两个场景。这里只覆盖本机的两个实例，
不验证跨物理机、跨平台、连接迁移、停机时长或外部服务的事务语义。

### Linux 后台取页与缺页信号的先后顺序

Linux 的 `PROT_NONE` 路径上，访问先触发同步缺页信号，后台线程可能在信号送达
或请求出队之前填好这一页。此时普通取页请求返回 0。若恰好填完最后一页，
`snapshot_lazy_active` 也已清零。两种情况下都要通过已有的 POSIX 分页线程查询
该地址对应的块是否已就绪。信号处理函数不直接获取快照锁。

x86-64 和 AArch64 的每个 shadow 线程分别记录上一次重试的地址。同一地址重试后
再次触发保护错误时，交回原来的写监视和访客信号处理路径。线程首次发现全部页
已到齐时仍检查这一次信号，后续同步信号无需再查询分页线程。userfaultfd 路径不变。

`tests/core/test_linux_lazy_fault.c` 固定先填页后处理信号的顺序，覆盖仍有缺页、
最后一页、两个线程各自重试和重复保护错误。Linux x86-64 的编程 Agent 示例还
覆盖 TCP 迁移。AArch64 的这项改动只做了交叉编译，未在真机上运行。

## Darwin 工作队列中的协作请求

`SNAPSHOT_DARWIN_PROCESS` 的版本 1 至 4 只保存普通和 overcommit 请求，恢复时
协作队列从空开始。版本 4 已扩展 IOKit 匹配掩码。没有协作请求时仍写版本 4，
有待处理的协作请求时写版本 5，在前两组计数后追加第三组。旧读取器会拒绝
不认识的必需节，避免把等待 Swift 任务的线程派到普通队列。

恢复入口由节表统一检查版本上限，并拒绝版本 0。`tests/core/test_darwin_workqueue.c`
检查版本 4、5 的往返、同一 QoS 下的线程复用以及排空后重新写版本 4。
