# VMIA 运行时重构计划

本文是总览。目标结构和所有接口的定义在 [refactor/ARCHITECTURE.md](refactor/ARCHITECTURE.md)，每个阶段的执行细则在 `refactor/` 目录下，按编号顺序执行。

| 文件 | 内容 |
| --- | --- |
| [refactor/ARCHITECTURE.md](refactor/ARCHITECTURE.md) | 目标架构：分层、作用域、接口、并发模型、扩展方向。接口的唯一出处 |
| [refactor/00-baseline.md](refactor/00-baseline.md) | 阶段 0：基线、交叉编译检查、`core/` 在 Linux 上的单元测试、持续集成 |
| [refactor/01-engines.md](refactor/01-engines.md) | 阶段 1：执行引擎划界，归档 Unicorn 路径 |
| [refactor/02-context.md](refactor/02-context.md) | 阶段 2：进程和线程对象、锁的归属、syscall 描述表、guest ABI 表 |
| [refactor/03-files.md](refactor/03-files.md) | 阶段 3：文件对象、挂载表、设备表 |
| [refactor/04-kernel.md](refactor/04-kernel.md) | 阶段 4：时间、信号、线程、内存、进程 |
| [refactor/05-engine.md](refactor/05-engine.md) | 阶段 5：统一执行引擎和 worker，Windows 的信号投递 |
| [refactor/06-hosts.md](refactor/06-hosts.md) | 阶段 6：宿主层收尾，Linux 成为第一等宿主 |
| [refactor/07-instance.md](refactor/07-instance.md) | 阶段 7：对象作用域和实例级服务 |
| [refactor/08-periphery.md](refactor/08-periphery.md) | 阶段 8：外围整理和目录归位（已完成：8.1、8.2、8.4） |
| [refactor/10-network.md](refactor/10-network.md) | Network egress: no network stack, the instance's egress handler, SOCKS5, the DNS hook |
| [refactor/11-snapshot.md](refactor/11-snapshot.md) | 快照和恢复：流格式、保存什么、guest 时钟、冻结、恢复的前提 |
| [refactor/90-known-defects.md](refactor/90-known-defects.md) | 盘点时发现的缺陷清单 |

## 事实来源和可信度

- 所有行号对应提交 `2a9b31f`。代码变动后行号会漂移，执行时以函数名为准。
- 结论来自阅读代码和在 Linux 上的交叉编译，**没有在 macOS 或 Windows 上运行过任何程序**。
- 标注"待确认"的条目是读代码时没能确认的，动手前先核实。
- 缺陷清单里的条目同样只来自读代码，修复前先写出能复现的用例。

## 目标

**五层，每层只知道自己该知道的；每一个扩展方向只需要改一层。**

| 层 | 内容 | 写几次 |
| --- | --- | --- |
| kernel | Linux 的对象和语义 | 一次 |
| abi | 一个 guest 架构的 syscall 号、结构体布局、信号帧 | 每个 guest 架构一次 |
| engine | 影子翻译引擎的骨架；每个 guest 架构一个翻译器 | 骨架一次，翻译器每个架构一次 |
| host | 一个宿主系统的原语 | 每个宿主一次 |
| worker | 把上面四层装起来 | 一次 |

完成之后：

| 要增加的东西 | 需要做的事 |
| --- | --- |
| 一个宿主系统 | 实现 `Host` 接口族 |
| 一个 guest 架构 | 一张 syscall 号表、一组结构体编码、一个信号帧编码、一个翻译器 |
| 一个文件系统 | 实现 `KernelFsOps`，在挂载表里加一行 |
| 一个设备 | 实现 `KernelFileOps`，在设备表里登记 |
| 一个 syscall | 写一个处理函数，在描述表里加一行，两个架构同时可用 |
| 一种执行方式 | 实现 `Engine` |

## 现状与目标的差距

1. **执行路径太多。** macOS 的 `worker.c` 里并存五条执行路径，Windows x64 里并存两条。
2. **进程和线程状态是全局变量。** 没有可以传递的上下文对象，信号掩码在 macOS 上存了两份。
3. **约 200 个 syscall 分支的语义在平台层。** `core/syscall.c` 把它们以 `GuestOperation` 加原始参数的形式转给平台，三个 worker 各实现一遍，行为各不相同。
4. **"哪个 syscall 加哪把锁"写在平台代码的 syscall 号列表里**（`host/win32/shadow_x86_64.c:1454-1492`）。
5. **两个 guest 架构各有一个大 `switch`。** 同一个 syscall 要接两次，x86-64 一侧漏接了不少。
6. **文件系统没有统一接口。** 虚拟文件系统和宿主文件系统靠"先问这个，返回 `PASSTHROUGH` 再问那个"的调用顺序拼在一起，漏问就是缺陷。
7. **同一个引擎有三份适配代码。** `host/darwin/fixed_native.c` 和 `host/win32/shadow_aarch64.c` 针对同一个翻译器各写了一遍缓存、回填、失效，连函数名都相同。
8. **信号投递绑在 macOS 上。** Linux 信号帧的构造以 Darwin 的寄存器结构为容器，Windows 的两个 worker 完全没有信号投递。
9. **跨进程共享的状态没有明确的归属。** 哪些对象在 `fork` 之后必须共享，靠的是各平台各自的配置。
10. **`core/` 自身依赖宿主。** 约 70 处 `_WIN32` 分支，非 Windows 分支还直接用了 macOS 专有接口，所以 `core/` 在 Linux 上编译不过，也就没有办法做单元测试。

## 已确定的决策

**D1：guest 代码一律经翻译引擎执行，原地执行退役。** 项目负责人改变了早先"两个执行引擎并存"的决定。原地执行没有安全点（做不到快照和迁移），执行不了指令策略和 guest CPU 模型，也让计划中的进程内沙箱无从实现；它唯一的好处是速度，而翻译器已接近原生。理由、能力盘点和进度见 [refactor/01-engines.md](refactor/01-engines.md)。

| 引擎 | macOS | Windows x64 | Windows ARM64 |
| --- | --- | --- | --- |
| shadow（影子翻译） | `fixed_native.c` | `engine/shadow/x86_64*.c`（`host/win32/shadow_x86_64.c`） | `aarch64_worker.c` |
| native（原地执行） | 已删除（含静态 PIE 和双映射 JIT 路径；双映射代码的失效已移植到影子引擎） | 已删除 | 无 |

Unicorn 加 AOT（macOS 路径 2，`fixed_elf.c`、`fixed_aot.c`）移到仓库根目录的 `archive/exec-legacy/`，冻结在归档时的状态，不参与构建（`archive/` 后来整个删除）。

**D2：管道有两种承载。** macOS 用宿主管道，Windows 用 `core/event/pipe.c` 的内存管道，两者实现同一个 `KernelFileOps`。这不是一条孤立的平台配置，而是作用域规则的结果：内存管道是进程级对象，`fork` 之后父子各有一份，所以只能用在不会 `fork` 的宿主上。阶段 7 把这条规则写进代码。epoll 的记账逻辑统一到 `core/event/epoll.c` 是可选项，见阶段 3 细则末尾。

## 设计约束

1. **语义归属。** 参数解码、guest 内存读写、标志校验、errno 选择在 kernel 层。Linux 结构体的字节布局在 abi 层。host 层的接口里不出现 Linux 常量，只使用 kernel 定义的规范类型。
2. **所有权。** 每一份内核状态属于线程、进程、打开文件描述、实例四个作用域之一，由对应的对象持有。见 ARCHITECTURE.md 的"所有权和作用域"。
3. **对象只走函数表。** 文件对象走 `KernelFileOps`，文件系统走 `KernelFsOps`。不按 `kind` 分支，不按路径前缀分支。
4. **锁属于 kernel。** worker 和引擎不按 syscall 号决定加什么锁。锁的层级沿用 `core/event/waiter.h:23-34`。
5. **接口只在一处定义。** 各阶段细则不重新定义 ARCHITECTURE.md 里的接口。执行中发现接口需要调整时，先改 ARCHITECTURE.md，再改代码。
6. **每个子步骤单独提交、单独可回退。** 一个子步骤只做一类改动：要么搬代码不改行为，要么改行为不搬代码。
7. **收回一段语义，就给它补单元测试。** `core/` 和 `abi/` 的测试在 Linux 上运行，不需要 macOS 或 Windows。

## 不做的事

- 不改变进程模型。一个 guest 进程对应一个宿主进程。
- Windows 的 `fork` 作为独立工作已在 x64 影子引擎上实现（快照，见阶段 7.4）；它与本计划共用 `core/vfork` 和信号投递。
- 不实现跨架构翻译（例如在 ARM64 宿主上运行 x86-64 guest）。阶段 5 之后它只是"再链接一个翻译器并让翻译器输出另一种指令"，但翻译器本身是独立的工作。
- 不写通用的 inode 缓存和目录项缓存。挂载表只做前缀匹配，每个文件系统自己解析路径。
- 不更换构建工具。
- 不顺手修缺陷清单里的问题，除非某一步的改动自然消除了它。

## 阶段和依赖

```mermaid
flowchart LR
    S0["阶段 0<br/>基线和测试手段"] --> S1["阶段 1<br/>引擎划界"]
    S1 --> S2["阶段 2<br/>上下文、锁、描述表"]
    S2 --> S3["阶段 3<br/>文件和挂载表"]
    S3 --> S4["阶段 4<br/>信号、线程、内存、进程"]
    S4 --> S5["阶段 5<br/>统一引擎和 worker"]
    S5 --> S6["阶段 6<br/>Linux 宿主"]
    S5 --> S7["阶段 7<br/>实例级服务"]
    S6 --> S8["阶段 8<br/>目录归位"]
    S7 --> S8
```

顺序的理由：

- **阶段 0 先建立测试手段。** 后面收回到 `core/` 的都是纯逻辑。`core/` 能在 Linux 上编译和测试之后，没有 macOS 和 Windows 机器的执行者也能验证自己的改动。
- **阶段 1 先划清引擎边界。** 选择引擎的逻辑集中到一处，内核层只经 `ExecHooks` 与引擎交互，后面各阶段改语义时不需要同时改引擎。
- **阶段 2 先立骨架。** 上下文对象、锁的归属、描述表、ABI 表是后面每一步的落点。先立好，阶段 3 和 4 就只是往里填，不会边填边改骨架。
- **阶段 3 在阶段 4 之前。** `mmap` 映射文件和 `execve` 打开可执行文件都需要文件层的接口。
- **阶段 5 在阶段 4 之后。** 语义全部收回之后，worker 里只剩引擎适配和宿主装配，这时合并引擎和 worker 才是纯粹的结构调整。
- **阶段 6 和 7 互不依赖，可以并行。**

| 阶段 | 规模 | 主要风险 | 闸门 |
| --- | --- | --- | --- |
| 0 | 中 | 无 | |
| 1 | 中 | native 到 shadow 的 `execve` 改走主栈（1.4）需要在 macOS 上验证 | |
| 2 | 大 | 改动面广但不改行为；syscall 热路径上多一次查表 | |
| 3 | 大 | macOS rootfs 代理的往返次数；路径解析是沙箱边界的一部分 | |
| 4 | 大 | 信号投递的时序；内存映射 | |
| 5 | 大 | 引擎快路径的性能；两份 aarch64 适配的实际差异 | 5.1：差异表（已通过，见 05-engine.md 附录） |
| 6 | 中 | 影子引擎在 Linux 上能否运行 | 6.3：三项前置探针 |
| 7 | 中 | `fork` 之后的对象语义 | |
| 8 | 小 | 无 | |

## 里程碑

每个里程碑是一个可以停下来、并且比之前更好的状态。

| 里程碑 | 完成的阶段 | 得到什么 |
| --- | --- | --- |
| M1 | 0、1 | 每个平台的执行引擎边界清楚、选择逻辑只在一处；`core/` 有单元测试和持续集成 |
| M2 | 2 | 状态有归属；一张 syscall 描述表，两个架构共用；重构进度可以用"`switch` 里还剩多少 `case`"来数 |
| M3 | 3、4 | Linux 语义只有一份。三个 worker 的行为差异只来自宿主能力。`GuestOperation` 删除 |
| M4 | 5 | 一个引擎骨架，一个 worker。Windows 有信号投递。Windows ARM64 与 x64 功能对齐 |
| M5 | 6、7、8 | 三个宿主。整个回归套件能在 CI 上跑。对象作用域有声明、有测试 |

## 每个子步骤的统一做法

1. 读对应细则里的"涉及位置"，用函数名重新定位行号。
2. 按"步骤"修改。
3. 运行 `tools/check_build.sh`（阶段 0 建立），必须全部通过，包括 `tests/core/` 的单元测试。
4. 在真实宿主上跑细则里列出的用例。执行者没有对应宿主时，在提交说明里写明"未在某平台运行"，不要写成已验证。
5. 对照"完成标准"逐条确认。
6. 单独提交。

遇到以下情况停下来报告，不要自行绕过：

- 闸门条件不满足。
- 细则里的事实与代码不符。
- 需要改动细则没有列出的文件才能编译通过。
- 需要改 ARCHITECTURE.md 里的接口才能继续。

## 最终验收

- `GuestOperation`、`GuestHost`、`core/syscall.c` 的两个 `switch` 不存在。
- `core/` 和 `abi/` 里没有 `_WIN32`、`__APPLE__`、`__linux__`，没有宿主头文件。
- `host/` 里没有 Linux 的结构体布局，没有 `-22` 这类字面量 errno。
- `engine/` 和 `arch/` 里没有宿主头文件。
- 仓库里只有一个 `worker_main`，只有一份翻译缓存的实现。
- 增加 Linux 宿主时，`core/` 和 `abi/` 的改动只有缺陷修复。
- 各套件在 macOS 和 Windows 上的失败名单不长于阶段 0 记录的基线；Windows 上 `signal.*` 通过。
- `PERFORMANCE_HANDOFF.md` 里的 Bun 和 Claude Code 指标不低于基线。
