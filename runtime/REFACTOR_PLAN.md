# VMIA 运行时重构计划

本文是总览。每个阶段的执行细则在 `refactor/` 目录下，按编号顺序执行。

| 文件 | 内容 |
| --- | --- |
| [refactor/00-baseline.md](refactor/00-baseline.md) | 阶段 0：基线、交叉编译检查、构建清单、已知的构建缺陷 |
| [refactor/01-exec-archive.md](refactor/01-exec-archive.md) | 阶段 1：执行后端收敛，旧执行路径归档 |
| [refactor/02-context.md](refactor/02-context.md) | 阶段 2：显式的进程对象和线程对象 |
| [refactor/03-syscalls-nonfs.md](refactor/03-syscalls-nonfs.md) | 阶段 3：收回时间、信号、线程、内存、进程类操作 |
| [refactor/04-syscalls-fs.md](refactor/04-syscalls-fs.md) | 阶段 4：收回文件类操作 |
| [refactor/05-portability.md](refactor/05-portability.md) | 阶段 5 和 6：`core/` 的宿主依赖、外围整理 |
| [refactor/90-known-defects.md](refactor/90-known-defects.md) | 盘点时发现的缺陷清单 |

## 事实来源和可信度

- 所有行号对应提交 `2a9b31f`。代码变动后行号会漂移，执行时以函数名为准。
- 结论来自阅读代码和在 Linux 上的交叉编译，**没有在 macOS 或 Windows 上运行过任何程序**。
- 标注"待确认"的条目是读代码时没能确认的，动手前先核实。
- 缺陷清单里的条目同样只来自读代码，修复前先写出能复现的用例。

## 目标

**Linux 语义只写一次，放在 `core/`；平台目录只提供宿主原语和一个执行后端。**

现状与目标的差距有四块：

1. **执行后端太多。** macOS 的 `worker.c` 里并存五条执行路径，Windows x64 的 `worker.c` 里并存两条。它们让每一次语义改动都要改多处。
2. **进程和线程状态是全局变量。** 没有可以传递的上下文对象，信号掩码在 macOS 上甚至存了两份。
3. **约 200 个 syscall 分支的语义在平台层。** `core/linux.c` 把它们以 `GuestOperation` 加原始参数的形式转给平台，三个 worker 各实现一遍。
4. **`core/` 自身依赖宿主。** 里面有约 70 处 `_WIN32` 分支，非 Windows 分支还直接用了 macOS 专有接口。

## 不做的事

- 不改变进程模型。macOS 上一个 guest 进程对应一个宿主进程。
- 不把 VFS 重写成完整的 inode 层。
- 不在本计划内实现 Windows 的 `fork` 和 Windows 的信号投递。这两项是功能缺失，单独立项。
- 不更换构建工具，不做与上述目标无关的目录调整。
- 不顺手修缺陷清单里的问题，除非某一步的改动自然消除了它。

## 已确定的决策

**D1：旧执行路径归档。** 只保留影子翻译引擎（macOS 的 `fixed_native.c` 加 `arch/aarch64/`，Windows x64 的 `x86_shadow.c` 加 `arch/x86_64/`）。其余路径移到仓库根目录的 `archive/exec-legacy/`，冻结在归档时的状态，不参与构建，不随后续重构维护。

归档范围：

| 路径 | 平台 | 说明 |
| --- | --- | --- |
| profile 改写 | macOS | 构建期为特定二进制生成 x18 补丁 |
| Unicorn 加 AOT | macOS | `fixed_elf.c`、`fixed_aot.c` |
| native rebase | macOS | `core/elf_rebase.c` |
| 原地原生执行 | macOS | 静态 PIE 的直接执行，与前三条共用 `map_image`、`enter_guest` 等代码，无法单独保留 |
| 静态 profile 陷阱改写 | Windows x64 | `find_profile`、`handle_trap` 等 |

"原地原生执行"目前仍在使用：所有不带解释器的静态 PIE 启动时都走它。归档它之前必须先让静态 PIE 走影子引擎并通过回归，这是阶段 1 的第一步，也是一个闸门。

**D2：管道和 epoll 保留两种后端。** macOS 的管道用宿主 `pipe()`，Windows 用 `core/pipe.c`，两边实现同一个 `KernelFileOps` 接口。epoll 的记账逻辑可以统一到 `core/epoll.c`，列为阶段 4 之后的可选项。

## 设计约束

1. **语义归属。** 参数解码、guest 内存读写、标志校验、errno 选择、Linux 结构体编码都在 `core/`。宿主接口的参数只使用 `core/types.h` 里的规范类型。
2. **所有权。** 进程对象拥有 FD 表、VFS、信号处置表和进程级待决信号、内存区域表、rlimit、umask。线程对象拥有信号掩码、备用栈、线程级待决信号、tid、`clear_child_tid`、robust list。打开文件描述拥有后端资源，引用归零时释放。
3. **文件对象只走 `ops`。** `GuestFdResource.kind` 最终只用于调试输出。
4. **跨进程可见的对象由宿主可共享的资源承载。**
5. **锁层级不变。** 沿用 `core/waiter.h:23-34` 的 Level 1 到 Level 8。
6. **每个子步骤单独提交、单独可回退。** 一个子步骤只做一类改动：要么搬代码不改行为，要么改行为不搬代码。

## 阶段和依赖

```mermaid
flowchart LR
    S0["阶段 0<br/>基线和构建"] --> S1["阶段 1<br/>执行后端归档"]
    S1 --> S2["阶段 2<br/>进程和线程对象"]
    S2 --> S3["阶段 3<br/>非文件类操作"]
    S2 --> S4["阶段 4<br/>文件类操作"]
    S3 --> S5["阶段 5<br/>core 的宿主依赖"]
    S4 --> S5
    S0 --> S6["阶段 6<br/>外围整理"]
```

阶段 1 排在最前面，因为它把需要同步修改的 worker 从"macOS 五条路径加 Windows 两条"减到每个平台一条，后面每一步的工作量都因此减少。阶段 3 和阶段 4 之间没有依赖，可以并行。

| 阶段 | 规模 | 主要风险 |
| --- | --- | --- |
| 0 | 小 | 无 |
| 1 | 大 | 静态 PIE 改走影子引擎后的行为和性能；约十个测试用例要迁移或归档 |
| 2 | 中 | 纯机械改动，量大 |
| 3 | 大 | 信号和内存映射 |
| 4 | 大 | macOS rootfs 代理的往返次数；Windows 缺少目录句柄 |
| 5 | 小 | 无 |
| 6 | 小 | 无 |

## 每个子步骤的统一做法

1. 读对应细则里的"涉及位置"，用函数名重新定位行号。
2. 按"步骤"修改。
3. 运行阶段 0 建立的交叉编译检查，必须全部通过。
4. 在真实宿主上跑细则里列出的用例。执行者没有对应宿主时，在提交说明里写明"未在某平台运行"，不要写成已验证。
5. 对照"完成标准"逐条确认。
6. 单独提交。

遇到以下情况停下来报告，不要自行绕过：

- 闸门条件不满足。
- 细则里的事实与代码不符。
- 需要改动细则没有列出的文件才能编译通过。

## 最终验收

- `GuestOperation` 枚举和 `GuestHost.operation` 已删除。
- `core/` 在 Linux、macOS、Windows 三个目标上都能编译，且不包含任何平台头文件之外的宿主专有接口。
- macOS 和 Windows 的 `worker.c` 里没有 Linux 结构体编码，没有 `-22` 这类字面量 errno。
- 各套件的通过数不低于阶段 0 记录的基线。
- `PERFORMANCE_HANDOFF.md` 里的 Bun 和 Claude Code 指标不低于基线。
