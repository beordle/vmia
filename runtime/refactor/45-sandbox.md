# 跨平台统一安全沙箱与两档执行模型（默认安全 / `--unsafe`）

目标：向用户屏蔽底层引擎与 OS 原语差异（shadow / window / hybrid / hv / seccomp / Landlock / Seatbelt / AppContainer），只暴露**默认安全**与**显式 `--unsafe` 高性能**两档语义；在不需要管理员权限的前提下，为 Linux、macOS、Windows 和 WebAssembly 建立一致的默认拒绝（Deny-by-Default）纵深防御边界，同时完整保留跨机型命名 CPU 基线与 `SNAPSHOT_SESSION` 热迁移能力。

## 1. 产品语义：极简两档（与窗口模式解耦）

| 档位 | CLI 用法 | 典型场景 | I/O 路径 | 安全边界 | 跨机热迁移 |
| --- | --- | --- | --- | --- | --- |
| **默认安全档** | `vmia run ...` | 不可信 / 多租户 / Agent 代码 | 经**零信任 Broker** 裁决并回传 fd（阶段 1 以 BPF 白名单 + Landlock / Seatbelt / AppContainer 兜底，阶段 2 全面收口为 Brokered I/O） | 每客体独立宿主进程 + 零权限 OS 笼子 + 零信任 Broker；**不需要窗口模式**，计算照样跑高速路径 | 100% 支持（命名 CPU 基线） |
| **不安全高性能档** | `vmia run --unsafe ...` | 用户自己的代码套快照 / 跨机热迁移 | Worker **直接本地读写文件与网络**（零 broker IPC 开销） | 跳过 OS 沙箱与 Broker 代理，计算与 I/O 全直通（Linux 自动启用 `shadow-hybrid`） | 100% 支持（同命名基线，快照与安全档互通） |

> **Shadow 窗口模式定位**：专用于无法 `fork` 独立进程的单进程平台（如 iOS / no-MMU 场景），与上述两档安全模型正交解耦。

## 2. 四道纵深防御边界（威胁模型）

1. **客体 ↔ 宿主内核（Syscall 边界）**
   - 客体指令流永不直接执行未拦截的宿主机系统调用：Shadow 翻译器拦截 `syscall`/`svc`；macOS `hv` 通过硬件 EL0→EL1 陷入；Linux Hybrid 通过 3 条 `seccomp-bpf`（`RIP < MM_ARENA_END → SECCOMP_RET_TRAP`）内核级强制拦截。
2. **客体 ↔ 跨机 CPU 语义（ISA / 时间 / 核心号边界）**
   - Shadow 白名单重发射 + Hybrid 对 `uops.info` 2026-03-29 全集 22,276 条 x86-64 指令形态的 32 项全页多字节排雷（$D \setminus \text{Covered} = \varnothing$）+ 运行时宿主机 `CPUID` 门禁（`hybrid_host_cpu_audited()`）。
3. **Worker 进程 ↔ 宿主机资源（OS 自沙箱边界）**
   - 纵深防御假设：即便同进程 worker 被恶意客体完全劫持，外层 OS 沙箱也确保其无法读取未授权宿主目录（如 `~/.ssh`、`/etc/shadow`、`Keychain`）、无法启动宿主外部程序、无法 `ptrace` 兄弟进程或 broker、无法绕过 `--egress deny` 访问外网。
4. **Worker ↔ Broker（零信任 IPC 边界）**
   - Broker 运行在沙箱外，将来自 worker 的一切 IPC、共享内存与句柄请求一律视为不可信外部输入（路径规范化防 `../` 越狱、权限/长度/fd 类型校验、代理凭据永不下发给 worker）。

## 3. 核心抽象（`core/host_sandbox.h`）

`core/` 不依赖任何宿主头文件，只根据 `RunSpec`（`--root`、`--upper`、`-v`、`$VMIA_HOME`、`--egress`、`--engine`）生成声明式策略 `HostSandboxPolicy`，由各平台在进入客体代码前单向不可逆地调用 `host_sandbox_enter()`：

- `read_paths` / `read_count`：只读白名单路径（`--root:ro`、只读 `-v`、`rootfs.pack`）。
- `write_paths` / `write_count`：读写白名单路径（`--upper`、可写 `-v`、`$VMIA_HOME`）。
- `allow_network`：`--egress deny` 时为 `false`。
- `allow_hypervisor`：macOS ARM64 `hv` 引擎需要访问 `Hypervisor.framework`。

## 4. 各平台落地矩阵

| 平台 | 默认安全档（零 root 权限） | `--unsafe` 高性能档 |
| --- | --- | --- |
| **Linux (x86-64 / AArch64)** | **阶段 1（Linux 3.5+ 全版本）**：`PR_SET_NO_NEW_PRIVS` + 区间压缩 **BPF 二分查找白名单（默认 `SECCOMP_RET_KILL_PROCESS`）**（~6 次比较，砍掉 300+ 未知/高危/未来 syscall）+ Linux 5.13+ 非特权 **Landlock LSM** 按 `read_paths`/`write_paths` 锁目录。<br>**阶段 2（Brokered I/O，对标 gVisor Sentry+Gofer）**：将路径类 `openat`/`stat`/`unlinkat`/`renameat2` 与 `socket`/`connect`/`bind` 迁入零信任 broker 经 `SCM_RIGHTS` 回传 fd，worker 单独叠加 **~25 syscall 极简白名单**（零路径、零网络 syscall，3.5/5.4 老内核亦可获同等强隔离）。 | 跳过 Landlock，保留 3 条 BPF 客体拦截 + 32 项指令排雷 + CPUID 门禁，自动启用页级原生/Shadow 混合加速（`node fib(34)` `-69.4%`）。 |
| **macOS (Apple Silicon)** | **`Hypervisor.framework`（Stage-2 硬件页表隔离 + 接近原生满速）** + 宿主 worker 侧 **App Sandbox / Seatbelt `(version 1) (deny default)`** 双层纵深防御。 | 跳过宿主侧 Seatbelt，保留 `hv` 满速。 |
| **macOS (Rosetta x86-64)** | Shadow 引擎 + **Seatbelt `(version 1) (deny default)`** 按 `HostSandboxPolicy` 动态生成 SBPL 放行白名单路径/IPC/网络。 | 跳过 Seatbelt。 |
| **Windows (x64 / ARM64)** | Shadow 引擎 + **AppContainer**（零默认文件/网络/注册表权限，按挂载目录显式授 ACL）+ **Job Object**（防 fork 炸弹、禁 UI/剪贴板、父退子死）。 | `--sandbox none` 跳过 AppContainer。 |
| **WebAssembly** | 浏览器 / Wasm 线性内存与 embedder 能力模型（天然默认安全）。 | 同左。 |

## 5. 关键子系统兼容性闭环

- **`execve`**：客体 `execve` 在 worker 进程内由 `core/task/execve.c` 加载 ELF，永不调用宿主 `execve(2)`；宿主 `execve`/`execveat` 在白名单中被彻底排除。
- **`fork` / `clone`**：Linux `seccomp` + Landlock、macOS Seatbelt、Windows AppContainer + Job Object 均由操作系统内核单向强制继承给所有子进程/子线程，子进程无法逃逸。
- **FUSE**：100% 用户态实现于 `core/fs/fuse`，不调用宿主机 `mount(2)` 或内核 `/dev/fuse`，在最严沙箱下零额外权限。
- **Mount（`--root` / `--upper` / `-v` / `rootfs.pack`）**：启动前由 `RunSpec` 静态确定并映射进 `HostSandboxPolicy`；`rootfs.pack` 仅需只读打开单个镜像文件。
- **网络（`--egress` / `-p`）**：`--egress deny` 在 OS 沙箱层禁绝出站；代理模式凭据仅驻留 broker，worker 无法绕过。

## 6. 分阶段实施路线图

- **阶段 1（立即落地）**：
  1. `core/host_sandbox.h` 与 `RunSpec.unsafe`（`--unsafe`）全端贯通；
  2. Linux：区间压缩 BPF 二分白名单（默认 `KILL`）+ Linux 5.13+ 非特权 Landlock LSM 目录白名单 + `--unsafe` 自动开启 `shadow-hybrid`；
  3. macOS：`host/darwin/sandbox.c`（Seatbelt `(version 1) (deny default)`）并在本机 Mac 实测；
  4. Windows：对接现有 AppContainer + Job Object，补充 `--unsafe` 联动。
- **阶段 2（Brokered I/O 终极收口）**：
  1. 将 Linux worker 的路径打开与网络连接迁入零信任 broker（复用现有 `SCM_RIGHTS` 通道）；
  2. 在 `broker.c` `fork()` 出 worker 后，为 worker 单独叠加 ~25 个 syscall 的极简 `seccomp-bpf` 白名单；
  3. 编写跨平台红队逃逸回归测试（验证被劫持 worker 读 `~/.ssh`、调用 `execve`/`ptrace`/未知 syscall 号均被内核直接拦截）。
