# 下一阶段的目录：core 分组和新目录

[19-layout.md](19-layout.md) 确立了层与层之间的目录（`core/`、`abi/`、`arch/`、`engine/`、`host/<os>/`、`worker/`）。本轮计划中的 `core/` 文件已全部归位。后续新增目录和 worker 的精简见 [23-roadmap.md](23-roadmap.md)。

表格中的原始布局对应提交 `ca20059`。

## 0. 结论

- `core/` 已按领域分组。syscall 分发器、描述表（`syscall.c`、`syscall_table.*`）和公共接口留在顶层。
- 分组和对应的建模改动**一起做**：哪条线先动到某个领域，就在那条线的第一个提交里先把这个领域的文件搬进子目录（只搬不改），再改逻辑。不为分组单独做一次大搬家。
- 新目录只有两个：`host/hv/`（hypervisor 提供者，等 KVM 原型），`worker/common.c`（worker 共用的编排，19-layout 第 20 步）。
- 不新增的：不为单进程窗口、M:N 预留目录（22 的结论是现在不做）。

## 1. core 的分组

```mermaid
flowchart LR
    Worker["worker：启动并装配 guest"] --> Dispatch["core：syscall 分发与公共接口"]
    Worker --> Host["host：宿主服务"]
    Worker --> Shadow["engine/shadow：执行引擎"]
    Worker --> Snapshot
    subgraph Core["core 的目录"]
        Dispatch --> Context["task / mm / ipc"]
        Dispatch --> IO["fd / fs / net / event"]
        Snapshot["snapshot：保存和恢复"]
        Instance["instance：共享对象、进程表和通信"]
        Util["util：通用工具"]
        Context --> Instance
        IO --> Instance
    end
```

| 子目录 | 放什么 | 今天的文件 | 对应的线（23） |
| --- | --- | --- | --- |
| `core/`（顶层） | 分发器、描述表、公共类型和宿主接口 | `syscall.c`、`syscall_table.*`、`types.h`、`guest.h`、`host.h`、`host_memory.h`、`host_sync.h`、`linux_errno.h`、`abi_wire.h`、`scope.h`、`trace.c`、`sys_misc.*` | — |
| `core/task/` | 进程和线程：生命周期、信号、凭据、exec | `task.h`、`sys_task.*`、`sys_process.*`、`signal.*`、`sys_signal.*`、`signalfd.*`、`vfork.*`、`sys_exec.*`、`exec_hooks.*`、`exec_record.*`、`program.*`、`image.*`（程序映像：装载、实例共享、直接映射）、`elf.c`、`elf_format.h`、`vdso.*`、`cred.*`、`sys_cred.*`、`clock.*` 已归入 | 1.3、1.4 |
| `core/mm/` | 地址空间 | `mm.*`、`guest_memory.c` 已归入 | 1.4 |
| `core/fd/` | fd 表、打开文件描述、文件 I/O、锁 | `fd_table.*`、`files.*`（原 `fs.*` 的 `KernelFiles` 部分）、`file_io.*`、`sys_file.*`、`file_lock.*`、`fasync.*`、`owner.*`、`fd_events.*`、`serial.*` 已归入 | 1.1-2、1.1-5、1.2 |
| `core/event/` | 等待和事件对象 | `epoll.*`（含 eventfd、timerfd 和实例级的 `KernelSharedEvents`）、`shared_events.h`、`shared_pipe.*`（`KernelSharedFifos`）、`host_ready.*`、`waiter.*`、`kernel_lock.*`、`wake.*`、`futex.*`、`pipe.*` 已归入 | 1.1-4 |
| `core/ipc/` | SysV、POSIX 消息队列 | 现有 `sysvipc.*` 已归入 | 1.1-7 |
| `core/perf/` | perf 事件：计数器、系统调用 tracepoint、环（perf-events.md） | `perf.*`、`perf_abi.h` | — |
| `core/instance/` | 实例共享内存和它的表 | `instance.h`、`instance_local.c`、`instance_limits.h`、`object.*`、`process_table.*`、`channel.*`、`lease.*`、`broker.*` | 1.1 全部 |
| `core/snapshot/` | 快照格式和各对象的记录 | `snapshot.*`、`snapshot_process_table.*` 已归入 | 1.5 |
| `core/fs/` | 文件系统（已有） | `mount_space.*`、`sys_mount.*`、`dcache.*`、`namecodec.*` 已归入 | — |
| `core/net/` | 网络（已有） | `socket.*`、`socket_state.*`、`sockopt.*`、`netlink.*` 已归入 | 1.1-6 |
| `core/util/` | 与内核语义无关的小工具 | `sha256.*` 已归入 | — |

说明：

- **文件系统接口和进程文件状态已拆分。** `core/fs/fs.h` 定义 `KernelFsOps` 及提供者使用的通用类型。 `core/fd/files.h` 定义 `KernelFiles`，负责 fd 表、cwd、umask、挂载视图和依赖该视图的路径解析。进程锁已拆（23 的 1.2）：路径调用只拿 `KernelLocks.files` 的读侧，`KernelFsOps.concurrent` 和 `KernelFileOps.concurrent` 说哪些文件系统和打开文件可以这样并行。
- **`kernel_lock.*` 放 `event/`**：它和 `waiter.*` 是同一套锁级别（`core/event/waiter.h` 的级别表）。1.2 拆锁之后锁仍按 syscall 类别拿（`mm`、`files`、`signals`），所以两个文件仍分开。
- **`futex.*` 放 `event/` 而不是 `instance/`**：共享表在实例里，但 futex 的语义（键、等待、requeue）和 epoll、等待同一层。`instance/` 只放"实例共享内存本身和通用的表"。
- **`clock.*` 放 `task/`**：guest 时钟的偏移是实例级的，但调用者全是进程和线程的 syscall。如果以后 timerfd 进 `event/` 需要它，再看。
- **头文件的引用路径**：`core/` 内部用相对于 `runtime/` 的路径（`#include "core/fd/fd_table.h"`），和今天 `core/fs/`、`core/net/` 的写法一致。

### 1.1 检查规则

`tools/layout_rules.txt` 加子目录之间的方向，防止分组变成摆设：

```
from core/instance: core/instance core/types.h core/host.h core/host_sync.h core/linux_errno.h
from core/event:    core/event core/instance core/types.h core/host.h core/host_sync.h core/guest.h
from core/fd:       core/fd core/event core/instance core/fs core/types.h core/host.h core/guest.h
from core/task:     core core/task core/mm core/fd core/event core/instance abi/...
```

意思是：`instance/` 在最底下，只依赖公共类型（实例共享内存里没有指向进程内对象的东西）；`event/` 在它上面；`fd/` 用 `event/` 和 `fs/`；`task/` 和分发器在最上面。具体规则在做第一次分组时按实际的引用写，`layout_known.txt` 记下当时违反的，只减不增。

### 1.2 什么时候搬

| 子目录 | 第一次动它的线 | 搬家提交 |
| --- | --- | --- |
| `core/instance/`、`core/fd/`、`core/event/` | 1.1-2 打开文件描述进实例（和 1.2 拆大锁一起） | 文件归位完成，两条线也都已做。原 `core/fs.*` 已拆到 `core/fs/fs.*` 和 `core/fd/files.*` |
| `core/snapshot/` | 1.5 快照格式 1 | 文件归位完成，格式相关工作见 1.5 |
| `core/mm/`、`core/task/` | 1.4 地址空间接口，或 1.3 删 `GuestHost` | 文件归位完成 |
| `core/ipc/` | 1.1-7 SysV 进实例 | 现有文件归位完成 |
| `core/util/`、`fs/`、`net/` 的补充 | 随上面任何一次 | 并进那次搬家 |

每次搬家提交加进 `.git-blame-ignore-revs`，`runtime/sources.txt` 和 `tools/layout_rules.txt` 在同一个提交里改。

## 2. engine

1.4 要把 engine 的全局状态改成每个地址空间一个对象。目录不变，文件内部拆：

| 今天 | 以后 |
| --- | --- |
| `engine/shadow/x86_64.c` 的 `static struct {...} engine`（查找表、代码银行、监视的页） | `engine/shadow/space.h` 定义 `ShadowSpace`；`x86_64.c` 的函数改成收 `ShadowSpace *` |
| `engine/shadow/aarch64.c` 的同类状态 | 同一个 `ShadowSpace` 的 aarch64 部分 |
| 线程状态（GS 指向的线程块） | 多一个指向 `ShadowSpace` 的指针 |

`ShadowSpace` 里与 ISA 无关的部分（监视的页、已释放的页、银行的分配）放 `engine/shadow/space.c`，两个 ISA 共用。今天 x86-64 和 aarch64 各有一份写监视的记录，这次合成一份，也顺带把 19-layout 5.5 记下的 Windows ARM64 写监视竞争修掉（需要真机）。

## 3. host

| 目录 | 变化 | 时机 |
| --- | --- | --- |
| `host/linux/` | 已加入 `process_table.c`（等待进程、派发通知、宿主 fork 和 reaper，19-layout 第 17 步） | 1.3 |
| `host/win32/` | 加 `shadow_x86_64.c`（引擎胶水约 320 行）、`shadow_aarch64.c`；`threads.c` 收 `kick_thread`；`file_locks.c` 删掉（并进 core 的锁表） | 1.3、1.1-5 |
| `host/darwin/` | 加 `instance.c` 的共享内存部分、`signals.c`、`memory.c`、`shadow_aarch64.c`；删 `instance_jobs.*`、`local_namespace.*`、`unix_message.*`、`guest_futex.*`；`darwin_guest.c` 和 `fixed_native.c` 拆完后不再存在 | 1.1-8、1.3，**真机** |
| `host/posix/` | 不变 | — |
| `host/hv/`（新） | hypervisor 提供者：`kvm.c`、以后 `whp.c`、`hvf.c`；共用的页表和 vCPU 循环在 `host/hv/` 顶层 | 1.4 的 KVM 原型之后 |

`host/hv/` 不属于任何一个宿主系统：同一个页表和 VM exit 处理在 KVM、WHP、HVF 上共用，各家只提供"建 VM、建 vCPU、映射内存、运行"四个原语。它在 `layout_rules.txt` 里的位置和 `host/posix/` 一样：被 `host/<os>/` 引用，自己只引用 `core`、`abi`。

## 4. worker

瘦身后的目标（19-layout 2.2 的行数估计）：

| 文件 | 今天 | 目标 |
| --- | --- | --- |
| `worker/linux_x86_64.c` | 1698 | 约 900 |
| `host/win32/shadow_x86_64.c` | 1664 | 约 900（fork 模拟的约 500 行暂留） |
| `host/win32/shadow_aarch64.c` | 766 | 约 400，以后和 x64 合成 `worker/win32.c` |
| `worker/darwin_aarch64.c` | 126（主体在 `host/darwin/darwin_guest.c` 1401 行） | 约 1000：编排从 `darwin_guest.c` 搬回来，宿主部分留在 `host/darwin/` |
| `worker/common.c`（新） | — | 约 400：快照恢复的线程循环等共用编排 |

`GuestHost`、`GuestOperation` 已删掉，worker 只剩装配：建 `Host` 表、建 `KernelProcess`、接实例、选引擎、启动第一个线程。

## 5. 不动的

- `abi/`、`arch/`：加新 guest 架构时按 ARCHITECTURE.md 的表加目录，和本文无关。
- `tests/` 按宿主分的目录（`tests/linux/`、`tests/windows/`）：测的就是各宿主，保持不变。`tests/core/` 的单元测试随 `core/` 分组，但文件名不需要带子目录。
- `cli/`、`display/`。
