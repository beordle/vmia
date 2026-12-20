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
- **网络（`--egress` / `-p`）**：`--egress deny` 在 OS 沙箱层禁绝出站；代理模式凭据仅驻留 broker，worker 无法绕过。沙箱禁绝的是宿主套接字，不是客体的：`--egress deny` 时 Linux 与 macOS 的 worker 由 `posix_host_net_set_offline` 改用无网络宿主的套接字表（`host/common/offline_net.c`，与 WebAssembly 宿主共用），客体 `socket()` 成功，出站 `connect`/`sendto` 得 `ENETUNREACH`，`127.0.0.1`/`::1` 回环由 core 在内存中实现照常可用（10-network.md “No network on the host”，`tests/net/run.sh` 的 `net-denied`、`net-loopback-deny`、`net-options-deny`）。broker 的 `BIO_SOCKET` 拒绝仍保留：被劫持的 worker 依旧拿不到任何宿主 `AF_INET`/`AF_INET6` 套接字。代价：`deny` 下 `-p` 发布端口在 Linux/macOS 上宿主不可达，跨进程 `SCM_RIGHTS` 传递 TCP/UDP 套接字得 `EOPNOTSUPP`。

### Darwin 客体的路径策略查询

客体的 `sandbox_check` 按 PID 或审计令牌查询目标进程的策略。已识别的路径操作先经过客体 VFS 解析，再按目标进程及版本查询。目标没有加载策略时，已解析的路径没有额外的沙箱限制。目标加载了策略时，仍按该策略判断。兼容模式记录了无法解析的策略时，路径查询保留 `ENOSYS`。查询结果不改变挂载权限、文件访问检查或宿主沙箱。策略字节码中的 `system-attribute` 谓词对 `apple-internal`（0）、`internal-build`（3）与 `developer-mode`（6）恒取否分支，对 `platform-binary`（7）按目标进程的已验证平台身份判断；在无已验证平台状态时返回 `EOPNOTSUPP`（`test_darwin_sandbox.c` 的 `check_system_attribute` 覆盖）。

检查 I 中的 `sandbox-path` 在 macOS 和 Shadow 上分别验证两种查询方式。测试进程先查询一个目录，再安装限制该目录的策略，最后核对被拒绝的目录和仍可读取的目录。

### Darwin 来宾的应用容器

在 macOS 25A362 的完整系统启动中，`sandbox_register_app_container` 向 Sandbox 的
`0x4b` 操作传递一个扩展到 64 位的目录描述符。来宾内核检查平台签名的
`com.apple.private.security.appcontainer-authority` 布尔授权，在同一目录节点上取得
路径和属主，只接受调用者拥有的 `/Users/<用户>/Library/Containers/<标识>/Data`
和系统用户的 `/private/var/root/Library/Containers/<标识>/Data` 形状。
描述符和宿主路径均不存入登记表。

每个实例至多保存 128 个目录。同一目录重复登记不占用新条目。写者在进程表锁内
追加记录，然后发布数量。路径解析后按组件边界检查，ASCII 大小写变体覆盖相同范围。
未命中时不取进程表锁。命中后检查有效用户和已验证的平台程序身份，原有文件权限、
配置文件和宿主限制继续生效。删除或重命名登记根目录及其父目录会被拒绝。
这是来宾内核中的路径限制，未覆盖已有的打开文件、任意别名、Unicode 等价名称或
第三方应用容器。仅随实例和快照保留，不改宿主的应用容器配置。

Sandbox 的操作 5、6、7 支持来宾进程专属的 `com.apple.sandbox.container`
文件扩展（标志 `0x30020`）。持有上述授权的同属主平台进程 `com.apple.secinitd`
可以给对应平台程序发放一次性随机字符串。发放时核对登记路径、目标签名标识、
属主、来宾 PID 和审计版本。仅目标进程能领取，领取后才允许访问对应目录，
释放句柄后撤销。每个进程仅有一个容器名额，不随 fork、exec 或快照传递。
其他扩展类别及通用配置文件的扩展谓词尚未实现。宿主沙箱不接收这些字符串。

进程表快照第 8 版在第 7 版后增加登记数量、每项的规范属主和目录路径。
恢复时重新校验路径、容量和重复项，从路径解析应用标识。签名信任不随快照恢复。
没有登记的实例继续写原来的版本。`test_darwin_sandbox.c`、`test_resolve.c`、
`test_snapshot_process_table.c` 和检查 I 的 `darwin_vault_owner.c` 覆盖路径、跨目录
访问、快照恢复及未授权的系统调用。完整 Linux 检查和其他宿主尚未验证。

## 6. 分阶段实施路线图

- **阶段 1（立即落地）**：
  1. `core/host_sandbox.h` 与 `RunSpec.unsafe`（`--unsafe`）全端贯通；
  2. Linux：区间压缩 BPF 二分白名单（默认 `KILL`）+ Linux 5.13+ 非特权 Landlock LSM 目录白名单 + `--unsafe` 自动开启 `shadow-hybrid`；
  3. macOS：`host/darwin/sandbox.c`（Seatbelt `(version 1) (deny default)`）并在本机 Mac 实测；
  4. Windows：对接现有 AppContainer + Job Object，补充 `--unsafe` 联动。
- **阶段 2（Linux Brokered I/O + 极简 worker 笼子，已完成并实测）**：
  1. 在 `host/linux/broker.{h,c}` 实现零信任 `LINUX_BROKER_IO` RPC（`BIO_OPENAT` / `BIO_FSTATAT` / `BIO_READLINKAT` / `BIO_MKDIRAT` / `BIO_MKNODAT` / `BIO_UNLINKAT` / `BIO_FCHMODAT` / `BIO_UTIMENSAT` / `BIO_SYMLINKAT` / `BIO_RENAMEAT2` / `BIO_LINKAT` / `BIO_FDPATH` / `BIO_SOCKET`），强制校验单段文件名（无 `'/'`、无 NUL、禁止 `".."`）并强制 `O_NOFOLLOW`，通过 `SCM_RIGHTS` 回传 fd；`--egress deny` 在 broker 侧拒绝 `AF_INET`/`AF_INET6` `socket()`（客体的 `socket()` 不因此失败：worker 此时不向宿主要套接字，见下文“网络”一条与 10-network.md “No network on the host”）；
  2. 在 `host/posix/dir_fs.{h,c}`、`host/posix/host_file.{h,c}` 与 `host/posix/host_net.c`（`host_net_broker.h`）接入可选零信任代理钩子，在 worker 锁定后关闭一切直接路径类/xattr/procfs 调用与 `socket(2)`；
  3. **纯加法白名单 + 参数灰名单 + 单源策略头文件（Single Source of Truth）**：
     - 在 `host/linux/syscall_policy.h` 维护唯一一份纯加法最小 worker 白名单（`vmia_worker_allowlist(out, cap, landlock_fs)`）、参数灰名单（`vmia_bpf_emit_graylist()`：拦截 `ioctl(TIOCSTI/TIOCLINUX)`、将 `kill`/`tgkill`/`rt_tgsigqueueinfo` 限制在 POSIX 默认 `Ign` 信号 `0`/`SIGCHLD(17)`/`SIGWINCH(28)`、`clone3 -> ENOSYS`、`userfaultfd -> ENOSYS`）以及 BST 字节码发射器（`vmia_bpf_emit_allow_bst()`，默认 `SECCOMP_RET_KILL_PROCESS`）；彻底消灭黑名单式补丁（删除旧 `harden_landlock_worker()`）与减法裁剪表；
     - `host/linux/syscall_filter.{h,c}` 提供统一入口 `linux_syscall_filter_install_worker(int landlock_fs)`：`landlock_fs=0`（Linux < 5.13）零路径 syscall + Brokered I/O，`landlock_fs=1`（Linux 5.13+）仅在 Landlock 约束下增量放开受限路径 syscall（0 IPC）；两种模式下 `SYS_socket`、`SYS_fchmod`/`SYS_fchown`/`SYS_f*xattr`、`SYS_pidfd_getfd`/`SYS_pidfd_send_signal`/`SYS_tkill`/`SYS_seccomp`/`SYS_sync`/`SYS_mlock` 等全部缺省即 `SECCOMP_RET_KILL_PROCESS`，且 `socket()` 与 `fchmod()` 统一经 Broker（`BIO_SOCKET` / `BIO_FCHMOD`）裁决；
  4. **共享内存元数据通道加速 + Linux 5.13+ 零 IPC 路径**：
     - Linux 5.13+（`linux_sandbox_landlock_active() == 1`）：Landlock 内核态已锁死目录，文件系统操作保持本地直通（0 IPC），`socket()` 与 `fchmod()` 走 Broker，seccomp-bpf 使用同一份纯加法 `linux_syscall_filter_install_worker(1)`（默认 `KILL`）；
     - Linux < 5.13（无 Landlock）：在 `broker.c` 增加 16 槽位 `MAP_SHARED` 共享内存通道（`BioShm`）+ `(dev, ino)` 去重 `dir_handle` 表 + 自适应短自旋/`futex` 线程，所有非 fd 元数据操作走共享内存，入口强制 `volatile` 单次拷贝至 Broker 私有栈彻底杜绝 Double-Fetch（TOCTOU），仅 `openat`/`socket` 走 `SCM_RIGHTS` 回传真 fd，seccomp-bpf 使用 `linux_syscall_filter_install_worker(0)`（默认 `KILL`）。
     - 这条通道也用于 Landlock 不生效的另一种情形：`--root /`（或任一 `/` 挂载）时 `host_sandbox_enter` 不建 Landlock 规则集，worker 同样走 Brokered I/O。
     - **唤醒协议（两侧各一对 Dekker）**：成员写槽位 `READY`，`doorbell` 加一，再读 `broker_sleeping`；broker 写 `broker_sleeping = 1`，再扫槽位、读 `doorbell`，未变才在 `doorbell` 上 `FUTEX_WAIT`。应答反向：broker 写 `DONE`，再读 `worker_sleeping`；成员写 `worker_sleeping = 1`，再读 `state`，仍是 `READY` 才在 `state` 上 `FUTEX_WAIT`。每一对“先写自己的字、再读对方的字”的四次访问必须全为 `memory_order_seq_cst`：broker 的 `DONE` 原为 `release` 写，x86-64 上是普通 `mov`，其后的读可越过它（存储缓冲区；编译器也可重排），broker 读到 `worker_sleeping == 0` 不唤醒，而成员已置位、仍读到 `READY` 并睡下：成员永远等一个已写好的应答，broker 空闲后睡在 `doorbell` 上。现场（`gdb`）：槽位 `(state, worker_sleeping) = (DONE, 1)`，成员在 `bio_shm_call` 的 `FUTEX_WAIT`，`serve_shm_thread` 在 `doorbell` 的 `FUTEX_WAIT`。`tests/linux/smoke.c` 的 `create-owner-race`（四个进程并发 `mkdir`，`--root /`）在 CI 上因此挂起；本机 6 进程各 10 万次 `stat` 的压测修复前 2/320 次挂起，修复后 0/800（x86-64；AArch64 上同一顺序由 `stlr`/`ldar` 保证，未运行）。
  5. **实测记录（Intel Xeon 6981E-C, Linux 5.4.241 无 Landlock）**：
     - **默认安全档（不加 `--unsafe`、纯加法白名单 + 共享内存 Brokered I/O + 自动 `shadow-hybrid`）**：
       - `node fib(34)`：**`133ms`**（对比纯 shadow `467ms` 提速 **3.51×**，与 `--unsafe` `133ms` 持平）；
       - `5000 × os.stat("/etc/hostname")`（Alpine rootfs）：**`29.7ms` (`5.94 µs/op`)**（对比 AF_UNIX `267.2ms` 提速 **9.0×**，距 `--unsafe` 本地直连 `28.6ms` 仅差 `+0.22 µs`）；
       - `python3 -c "import sqlite3, json, urllib.request"`：AF_UNIX `552ms` → 共享内存通道 **`381ms` (-31.0%)**；
       - 纯加法最小白名单实机回归（`sh`、`python3` `sqlite3` + 回环 TCP + `subprocess` + `chmod`/`fchmod`、`:ro` 挂载 `open`/`fchmod` 全部 `EROFS`、`--egress deny` 下 broker 拒绝宿主 `socket()`（`EACCES`，worker 自身不可见）、`5000 × os.stat`）全部通过，零 `SIGSYS`；
     - Linux ARM64（`aarch64-linux-musl`）与 macOS arm64 交叉编译通过（Linux ARM64 与 Windows x64/ARM64 为编译级验证，未原生运行）。
  6. **CBMC 6.11.0 形式化验证六件套（全部单源直连生产代码，总计 4,908/4,908 条属性 `UNSATISFIABLE` + 4 项反空洞变异全部命中）**：
     - [cbmc_broker_io.c](../../tests/security/cbmc_broker_io.c)（**429/429**）：逐字节撕裂读取 + 拷贝后并发篡改 + AF_UNIX 完整解包/`BIO_REGDIR`/`BIO_FDPATH`/`BIO_FCHMOD`/`BIO_SOCKET` 协议白名单 + `--conversion-check`，并附 2 项反空洞变异测试（`-DINJECT_DOUBLE_FETCH_BUG` 与 `-DINJECT_LINKAT_FOLLOW_BUG` 均确认报反例）；
     - [cbmc_broker_stateful.c](../../tests/security/cbmc_broker_stateful.c)（**255/255**）：多步链式 VFS 归纳禁锢证明（含宿主机机密文件、`:ro` 只读挂载目录、指向宿主机的符号链接、动态 fd 表与 `dir_handle` 表，证明任意 3 步链式攻击均无法打开/硬链接/stat/删除宿主机机密 inode 或改写 `:ro` 挂载，含 `BIO_FCHMOD` 与 `BIO_LINKAT` 双侧 `:ro`）；
     - [cbmc_seccomp_bpf.c](../../tests/security/cbmc_seccomp_bpf.c)（x86-64：`landlock_fs=0` **438/438** + `landlock_fs=1` **438/438**）与 [cbmc_seccomp_bpf_arm64.c](../../tests/security/cbmc_seccomp_bpf_arm64.c)（AArch64：`landlock_fs=0` **417/417** + `landlock_fs=1` **417/417**）：直接 `#include "../../runtime/host/linux/syscall_policy.h"`（零手抄表、零模型/代码漂移），在内置 Linux cBPF 虚拟机上对生产 `vmia_worker_allowlist()` + `vmia_bpf_merge_ranges()` + `vmia_bpf_emit_graylist()` + `vmia_bpf_emit_allow_bst()` 生成的字节码在**双架构全 64 位 `(arch, nr)` + `(rip, arg1, arg2)` 空间**证明充要等价与全量安全不变量；
     - [cbmc_aarch64_decode.c](../../tests/security/cbmc_aarch64_decode.c)（**501/501**）：直接 `#include` 生产 `arch/aarch64/decode.c` 与 `insn_isa.c`，在**全 $2^{32}$ 42.9 亿条 32 位 AArch64 指令空间**（同时覆盖命名 CPU 基线与 `--cpu host`）穷举证明：一切跳转指令（含 PAC `BRAA`/`BLRAA`/`RETAA` 与 `ERET`/`DRPS`）与异常生成指令（`SVC`/`HVC`/`SMC`/`BRK`/`HLT`/`DCPS`）绝不原样发射、`MRS/MSR TPIDR_EL0` 与 `TPIDRRO_EL0` 绝不泄露宿主 macOS pthread TSD（Linux 客体读 `TPIDRRO_EL0` 恒回确定性 `0`），且 Group B（`op0 = 101x`）一切指令绝不污染宿主保留寄存器 `x28`（`AArch64ThreadState *`）与 `x18`（附 `-DINJECT_AARCH64_PAC_BUG` 反空洞变异校验）；
     - [cbmc_x86_decode.c](../../tests/security/cbmc_x86_decode.c)（**2,013/2,013**）：直接 `#include` 生产 `arch/x86_64/decode.c` 与 `insn_policy.c`，在**全 $2^{120}$ 15 字节 x86-64 指令空间**符号化证明：64 位模式下空段前缀 `26/2E/36/3E` 绝不清除先前的 `FS(64)`/`GS(65)` 前缀（修复 `0x65 0x3E` 真机验证的段前缀绕过）、所有系统/逃逸指令（含 UINTR `CLUI`/`STUI`/`UIRET`/`TESTUI`/`SENDUIPI` 与 `URDMSR`/`UWRMSR`）100% 归入 `x86_insn_system != X86_SYSTEM_NONE`，并证明 `x86_hybrid_has_forbidden_bytes()` 在页内任意偏移及跨页边界（含独立 `mmap` 尾部截断）绝不漏放任何双字节/三字节禁令指令（同时修复 `hybrid_scan_page_bytes()` 遇到 `0xCC` 误 `break;` 漏扫同页后续函数及非 ELF 头只读页 `start_off` 漏扫前部的问题；附 `-DINJECT_X86_GS_DS_BUG` 反空洞变异校验）；
     - macOS Apple Silicon（`aarch64-macos`）`--engine hv` 与 `--engine shadow` 均已在本机实测 Seatbelt `(version 1) (deny default)` + `:ro` 只读拦截 + `--unsafe`，并在 [host/darwin/sandbox.c](../host/darwin/sandbox.c) 补齐 SBPL 控制字符注入防护与最小权限收紧。
  7. **2026-12-11 在 Linux x86-64 上实测补上的缺口**（本机，`tests/linux/run.sh` 与手工复现；macOS、Windows 不受影响，未改）：
     - `restart_syscall` 加进实例和 worker 两份白名单：被 SIGSTOP/SIGCONT（`^Z` 再 `fg`）或调试器附着打断的 `nanosleep`、`poll` 由内核经它续上，原先进程因此被 `SIGSYS` 杀掉（exit 159）。它只让内核接着做一个已被允许的调用，不带来新的能力。
     - `userfaultfd` 不在白名单里，原先 `--lazy` 恢复一调用它就 `SIGSYS`；现在灰名单让它返回 `ENOSYS`，和 `vm.unprivileged_userfaultfd=0` 的宿主一样，懒恢复走 `host/posix/snapshot_lazy.c` 的缺页路径。它仍不放行：它是内核漏洞利用常用的原语。CBMC 两份 seccomp 证明加了"必须 `ENOSYS`"的断言。
     - worker 的宿主 socket 只有一个来源 `posix_host_socket`（`host/posix/host_net_broker.h`）：guest 的 socket 和 worker 自己的取数（`host/posix/fetch.c`，HTTP 快照的 Range 请求）都从 broker 拿，原先后者直接 `socket(2)` 被杀。
     - `vmia restore FILE` 在进入 Landlock 之前打开快照文件，worker 持有这个描述符，Landlock 不需要放行它的路径；原先打开时 `EACCES`。
     - **worker 给自己发信号。** `restrict_signals` 让 `tgkill` 只能发 `SIGCHLD`，而 worker 以宿主默认动作结束（`host/linux/signals.c` 的 `default_action`）和作业控制的停止（`linux_signals_stop_host`，`SIGTSTP`）都要给自己发信号：原来用 `tgkill(getpid(), gettid(), sig)`，得到 `EPERM`，于是只发给 `vmia` 的 `SIGTERM` 结束不了 guest（check L 的 `filters` 因此一直挂住），作业停止则在 `restart_syscall` 补上之前直接 `SIGSYS`。cBPF 看不出 `tgkill` 的目标是不是自己（过滤器随 fork 继承，pid 不能写成常量），所以改走 `pidfd_send_signal(PIDFD_SELF_THREAD, ...)`：第一个参数是常量 `-10000`，graylist 按完整 64 位比较，只放行这一个目标，其余 `pidfd_send_signal` 一律 `EPERM`（`host/linux/syscall_policy.h`，两份 CBMC 证明都覆盖）。发信号的唯一入口是 `linux_signal_self`（`host/linux/syscall_filter.h`）：策略和用法放在同一个模块里。哨兵值要以 `long` 传给 `syscall(2)`：它的参数是变参，`int` 只填寄存器的低 32 位，高 32 位实际是 0，内核只看低 32 位所以照样成功，过滤器却比较全部 64 位，答 `EPERM`（起初正是这样，worker 结束不了自己，guest 的 `kill(other, SIGKILL)` 后 `waitpid` 看不到“被信号杀死”，check L 的 `shadow-cred-root` 里 `kill-permission` 失败）。内核没有这个哨兵值时（较旧的内核；它从哪个版本开始有，这里没有核实）它答 `EBADF`，谁也收不到，此时退回 `tgkill`，这只在没有装 worker 过滤器时才会成功；默认动作仍然没能结束进程时，worker 以 `exit_group(128 + sig)` 结束，而不是继续运行。guest 看到的等待状态不靠宿主进程怎么死：core 在交给宿主结束进程之前，先把“死于哪个信号”记进进程表（`kernel_ptable_dying`：信号的默认动作 `core/task/sys_signal.c` 的 `default_action`，线程和致命故障的 `core/task/guest_thread.c`，以及 worker 的 vfork 子进程；它不取锁，因为可能在宿主信号处理函数里调用），`kernel_ptable_host_exited` 以它为准，所以父进程的 `waitpid` 照样看到被信号杀死（连同表决定的 core 位）。起初没有这一步：runner 的内核没有哨兵值，LTP 的 `abort01`、`signal01`、`munmap01` 看到子进程“正常退出”（run 49125081024）。第一版只在 `guest_thread.c` 里记账，漏了信号默认动作这条路，runner 上这三项照旧失败（run 49129099229）；把内核的 `pidfd_send_signal` 换成固定答 `EBADF` 模拟旧内核，补上 `default_action` 之后 `abort`、`SIGSEGV`、`SIGKILL` 的子进程都报“被信号杀死”。旧内核上作业停止仍然停不下来：这一点记在 90-known-defects.md。在 Linux 6.18 x86-64 上验证过：只发给 `vmia` 的 `SIGTERM` 让它以 143 退出（修复前一直运行到 guest 自己结束）；对整个进程树先 `SIGSTOP` 再 `SIGCONT`，guest 跑完（修复前 `SIGSYS`，159）。check L 的 `shadow-stop-continue` 测这一条。没有在没有这个哨兵值的内核、arm64 宿主上跑过。宿主故障的路径起初还留着 `raise()`（musl 的 `raise` 是 `tkill`，两份白名单上都没有）：引擎处理不了的宿主 `SIGSEGV`/`SIGBUS`/`SIGILL`（`host/linux/shadow_x86_64.c`、`shadow_aarch64.c`、`interp_x86_64.c`，以及 shadow 的致命翻译故障 `fault`、hybrid 的 `SIGSYS`），和 broker 跟随 pid 1 停下的 `follow_first`（`SIGTSTP`，broker 的白名单同样没有 `tkill`）。worker 自己的 bug 因此被过滤器杀掉、显示成 `SIGSYS`（"Bad system call"），看起来像少放行了一个系统调用：2026-12 `park` 在 FIFO open 里那次 "Bad system call" 其实是 `core/event/shared_pipe.c` 的重复释放（34-wasm.md 第 7 节）。现在都经 `linux_signal_self`；没有哨兵值的内核上回退的 `tgkill` 被拒，同步故障在处理函数返回、默认动作已恢复后再触发一次，照样以原信号结束，`fault` 退回 `_exit(128 + sig)`。在 Linux 6.18 x86-64 上验证过：把那次重复释放放回去，`vmia` 以 `SIGSEGV`（139）结束而不是 `SIGSYS`（159）。`follow_first` 这一条没有在终端下跑过。
     - **broker 被一个等待对端的 open 卡住。** 没有 Landlock 时（`--root /`、旧内核）worker 的 open 都由 broker 代办，而 broker 在一个线程里依次处理所有请求。笼子里没有属主记录（下一条），FIFO 就是宿主自己的 FIFO；guest 以只读或只写打开一个还没有对端的 FIFO 时，Linux 让 open 等对端，broker 就替它等在 `openat` 里：整个实例的文件请求都停了，broker 自己的信号也处理不了（只发给 `vmia` 的 `SIGTERM` 也结束不了）。check L 的 `shadow-fork-blocked`、`shadow-exec-blocked` 和 `park` 因此一直挂住。现在 broker 先看目标（`open_may_wait`：FIFO，且不带 `O_NONBLOCK`、`O_PATH`，也不是 `O_RDWR`），这样的 open 交给自己的线程去做（`open_fifo_later`），主线程接着服务别的请求。协议上多了一个临时答复：broker 先回 `BIO_WAITING`，open 的结果随后在同一个回复 socket 上发出（`bio_exchange`）。worker 只在收到 `BIO_WAITING` 之后的等待里允许被 guest 的信号打断，打断后得到 `EINTR`，和宿主自己的 open 被打断一样，core 按 `SA_RESTART` 决定重来还是返回；其它请求的等待照旧不可打断，所以普通文件的 open 和 stat 不会凭空出现 `EINTR`。worker 放弃等待时关掉回复 socket，broker 的看守线程就用 `tgkill`（instance 过滤器不允许 musl `pthread_kill` 用的 `tkill`）给 opener 发 `SIGRTMIN+4` 结束那次 open，免得它变成 guest 没有建立的对端；恰好在放弃那一刻完成的 open 不发出、立即关闭，对另一端来说只是一瞬间的对端。guest 若在检查之后才把一个 FIFO 换到这个名字上，只会卡住它自己实例的 broker。broker 的 CBMC 证明只覆盖请求一侧，答复的这一步不在其中。
     - **笼子里不能在宿主目录绑定 AF_UNIX。** 宿主目录里的 socket 节点原本是“空的普通文件加上一条记录”（标记，`core/fs/hostfs.h`），记录存在用户扩展属性里。笼子关掉了扩展属性（`host_file_caged`），所以 bind 一律 `EPERM`（check L 的 `shadow-unix` 有 29 项失败）。现在和 FIFO 一样，写不了记录时退回宿主自己的 socket 节点（`KernelHostfsLower.native_socket`，只有 Linux 的 `dir_fs` 有）：节点上不绑定任何宿主 socket，core 仍然按节点的 dev、ino 认 guest 的 socket（refactor/14-unix-sockets.md），Landlock 的可写路径本来就允许 `MAKE_SOCK`。属主记录由 broker 代办之后（下一条），FIFO 和 socket 又是标记，这条退路只在宿主文件系统不支持用户扩展属性时才用到。
     - **属主记录由 broker 代办（`BIO_OWNER`）。** 笼子仍然没有任何扩展属性调用；worker 的属主读写（`host/posix/host_file.c` 的 `owner_call`）交给 broker：`BIO_OWNER` 带一个 `HostOwnerOp`（读、写、删 vmia 自己的那一条属性，或 stat），目标是 worker 持有的目录 fd 加一个单段名字，broker 用同一个 `host_owner_attribute` 去做，所以属性名写死为 `KERNEL_OWNER_XATTR`，名字不跟符号链接（`"."` 是 worker 持有的那个文件本身），写和删在 `:ro` 挂载上答 `EROFS`，写入的长度不超过 `KERNEL_OWNER_MAX`。chown 里顺带的 chmod 也走 broker：已打开的文件用 `BIO_FCHMOD`，名字在没有 Landlock 时用 `BIO_FCHMODAT`。代价：有记录的文件在 owner 缓存（`core/fd/owner.h`）未命中时，每次读记录多一次往返；没有记录的文件不变。在 Linux 6.18 x86-64 上验证过：Alpine 根（Landlock）下 `chown 7:8`、`chown 1000:1000`、`chmod 4755` 和 `mkfifo` 的结果和不装过滤器时一致（修复前 `EPERM`）；`--root /`（broker 模式）下 check L 的 `shadow-cred-*` 全部通过，`cred root` 25 项全过（修复前 17 项）。CBMC 的 broker 证明加了 `BIO_OWNER` 的约束（属性只写在单段名字上、不跟链接、`:ro` 不写、长度有界、答复不越界）。没有在旧内核（无 `getxattrat`）、arm64 宿主上跑过。
     - **已打开文件改时间（`futimens`）由 broker 代办。** `futimens` 是 `utimensat(fd, NULL, ...)`，没有 Landlock 时它不在 worker 白名单里，`touch` 一个已有文件就 `SIGSYS`（main 上就有）。和 `fchmod` 一样，它要守住 `:ro` 挂载，所以不在过滤器里按参数放行，而是 `BIO_UTIMENSAT` 的名字为 `"."` 时，broker 对 worker 交来的 fd 本身做 `futimens`（对目录 fd 这和原来的 `utimensat(fd, ".")` 结果相同）。两种模式都走 broker（`host_file_set_futimens_broker`）。CBMC 的 broker 证明覆盖了它（`:ro` 不改）。
     - **快照读自己的 fdinfo 和 pagemap 由 broker 代办（`BIO_FDLOCKS`、`BIO_PAGEMAP`）。** 快照要列出每个描述符上的锁（`/proc/self/fdinfo/N` 的 `lock:` 行，`file_held_locks`），并用 `/proc/self/pagemap` 跳过从没碰过的页（`linux_memory_untouched`，fork 的复制也用它）。笼子里 worker 不打开任何 `/proc` 路径：没有 Landlock 时直接 `SIGSYS`，有 Landlock 时打不开，快照报 “cannot list the locks of descriptor 0”。现在 broker 替它读：路径由 broker 用内核核实过的发送者 pid 自己拼（`/proc/<sender>/fdinfo/N`、`/proc/<sender>/pagemap`），所以只能是发送者自己的；POSIX 锁的属主是发送者的文件表，broker 读自己的 fdinfo 看不到，必须读发送者的。fdinfo 只回 `lock:` 行，放不下时答 `ENOSPC`（快照因此拒绝，而不是少记一个锁）；不靠 `ino:` 行核对文件，因为不是每个内核的 fdinfo 都有它（这台 6.18 就没有）。pagemap 每次最多 512 项，只回标志位（55 到 63 位），从不回物理页号。读 pagemap 的两处（`host/linux/memory.c`、`shadow_x86_64.c` 的共享模板）合成一个 `linux_memory_pagemap`。在 Linux 6.18 x86-64 上验证过：`--root /` 下动态链接的 guest 快照、恢复后接着数下去，快照大小和不装过滤器时相差 5 字节（1555795 对 1555790）；check L 的快照测试由 33 项通过升到 39 项。CBMC 的 broker 证明加了这两个操作的边界（不带名字、数量和答复有界、不出物理页号），只是框架层面的约束，没有建模 `/proc` 本身。
     - **笼子里的 `open(O_TMPFILE)`、`--serial` 和持久翻译缓存（`BIO_LINKFILE`、`BIO_SERIAL`、`BIO_CACHE`）。** 没有 Landlock 时（`--root /`）这三样都在 worker 里直接调了路径系统调用，check L 的 `shadow-tmpfile`、`shadow-serial` 因此 `SIGSYS`（状态 159），持久缓存在 `linux_shadow_share_keep` 里见笼子就不存（`shadow-cache-*`）；有 Landlock 时缓存目录（`$VMIA_HOME`）本来就不放行，缓存既不取也不存。main（8d6a1e42）上同样失败。现在：(1) 宿主目录里的 `O_TMPFILE`（`host/posix/dir_fs.c` 的 `fs_tmpfile`）在有 broker 操作表时由 broker 打开（`BIO_OPENAT` 名字 `"."` 加 `O_TMPFILE`，`:ro` 挂载答 `EROFS`），给它起名（`linkat` 空路径、`/proc/self/fd` 加 `AT_SYMLINK_FOLLOW`）走新的 `BIO_LINKFILE`：worker 送目录 fd 和文件 fd，broker 只接受普通文件、目录不在 `:ro` 挂载上，名字是单段，按宿主内核的规则链接（无名文件只有 `I_LINKABLE` 的才行）；(2) `--serial` 的端口在 broker 启动之前授权（`authorize_serial_ports`），broker 有那张表，`BIO_SERIAL` 只带端口号和 guest 的打开标志，broker 用同一个 `host_serial_open` 打开并回传 fd，从不按 worker 给的路径打开；(3) 持久翻译缓存的目录归 broker（`linux_broker_set_translation_cache`），worker 不在那里拼任何路径：第一个进程在运行 guest 之前用 `BIO_CACHE` 报一次文件名（16 位十六进制，只收一次、只收 guest pid 1 的宿主进程），之后只能对这一个文件做固定的几步：取得只读 fd、摸一下或删掉它、取得一个新临时文件的写 fd、让 broker 改名换上去（并清扫过期文件）、丢弃临时文件或连同旧文件一起删掉。实例结束时没收尾的临时文件由 broker 删。被攻破的 pid 1 worker 最多能改写它自己这个程序的缓存文件，这与 30-persistent-translations.md 第 1 节"防篡改：不防"一致。在 Linux 6.18 x86-64 上验证过：`--root /` 下 `shadow-tmpfile` 输出与宿主内核一致、`shadow-serial` 全过、`shadow-cache-*` 全过；Alpine 根（Landlock）下第二次运行取到第一次存的 1175 项（新检查 `shadow-cache-sandboxed`）。CBMC 的 broker 证明没有为这三个操作加约束。
     - **客体自己的扩展属性由 broker 代办（`BIO_XATTR`）。** 笼子没有任何扩展属性调用，但客体的 `setxattr`/`getxattr`/`listxattr`/`removexattr` 及其 `l*`、`f*` 形式原先仍在 worker 里直接调宿主：描述符上的经 `host_file_fd_xattr`（`fsetxattr` 等），路径上的经 `dir_fs.c` 的 `fs_*xattr`（`/proc/self/fd/N/name` 上的 `lsetxattr` 等），两种模式（Landlock 与否）下都被内核以 `SIGSYS` 杀掉整个实例（状态 159；`apk add gstreamer-ptp-helper` 设 `security.capability` 时就是这样）。现在 POSIX 宿主只有一个原语 `host_xattr_at(dir, name, nofollow, op, ...)`（`host/posix/host_file.h`；`name` 为 NULL 是描述符本身，只用 `f*` 调用，`O_PATH` 描述符照 Linux 答 `EBADF`；`"."` 是 `dir` 指的文件，`O_PATH` 时经它的路径），`host_file_xattr_at` 在未锁定时自己调它，锁定后交给 `host_file_set_xattr_broker` 设的 broker（`linux_broker_xattr`，和属主 broker 在同一处设，两种模式都设；锁定而没有 broker 时答 `EOPNOTSUPP`，不调宿主）。描述符上的调用和 `dir_fs` 的路径调用都走它，路径调用的名字由 worker 的逐段解析给出（链接已在客体根内解析过）。`BIO_XATTR` 的请求：`arg1` 是 `KernelXattrOperation`，`arg2` 是 `KXATTR_CREATE`/`KXATTR_REPLACE` 加“描述符本身”和“值在文件里”两位，`arg3` 是大小，名字是单段（`"."` 是 worker 持有的文件），`d2` 是属性名（设置时小值跟在它的 NUL 后面）。broker 是信任边界，自己再检查一遍：名字不跟符号链接（`"."` 除外），vmia 自己的属性（`user.vmia.*`：属主记录、probe、Darwin 的目录标志和存储标签、rootless）读答 `ENODATA`、写答 `EPERM`，列表里滤掉（列表先整个读出再滤，所以大小查询答的就是客体看到的大小），`:ro` 挂载上的设置和删除答 `EROFS`，属性名 1 到 255 字节（否则 `ERANGE`），值不超过 Linux 的 64 KiB（`XATTR_SIZE_MAX`，设置超过答 `E2BIG`，和 core 一致；读和列表的缓冲上限也是它）。消息上限 `BIO_MAX_PAYLOAD`（4352）放不下大值，所以不截断：设置的值大于 2048 字节时 worker 把它写进一个 memfd 随请求送去，broker 只收大小正好的普通文件；读出或列出的内容大于答复的 4096 字节时 broker 放进一个 memfd 送回。在 Linux 6.18 x86-64 上验证过（宿主以 root 运行）：check L 新加的 `shadow-cred-xattr`（`--root /`，broker 模式）、`shadow-cred-xattr-rootfs`（Alpine 根 `:ro` 加卷，Landlock 模式）、`shadow-cred-xattr-tmpfs`（宿主 `/dev/shm` 作卷，取得 60000 字节的值和 7600 字节的列表，走两个方向的 memfd）和 `shadow-cred-xattr-uncaged`（`--debug no-seccomp`）与原生运行逐行一致，覆盖描述符、路径、跟随链接和 `l*` 形式、`XATTR_CREATE`/`XATTR_REPLACE`、`ERANGE`、空值、`user.*` 和 `security.capability`；修复前 `shadow-cred-xattr` 在第一个 `fsetxattr` 处以 159 结束。没有做的：CBMC 的 broker 证明（`tests/security/cbmc_broker_io.c`）没有为 `BIO_XATTR` 加约束（这里没有 cbmc）；broker 对 `security.*`、`trusted.*` 不另加限制，由宿主内核按 broker 的权限裁决（宿主不是 root 时客体的 root 设 `security.capability` 得 `EPERM`，和以前不锁定时一样）；没有像属主记录那样借属主的权限位；没有在旧内核、arm64 宿主上跑过；`gstreamer-ptp-helper` 的 `apk add` 本身没有在这里重跑（需要网络），只跑了等价的调用。
     - **魔术链接的重新打开（`BIO_REOPEN`）。** 打开 `/proc/self/exe`、`/proc/self/fd/N` 要得到一个新的打开描述（03-files.md“魔术链接打开新的打开描述”），宿主文件的做法是打开宿主的 `/proc/self/fd/<fd>`。没有 Landlock 时 worker 不开任何路径，这一步交给 broker（`host_file_set_reopen_broker(linux_broker_reopen)`，只在这一种模式下设）：请求不带名字，只带 worker 持有的 fd 和打开标志；broker 把标志限制在访问模式、`O_APPEND`、`O_NONBLOCK`、`O_TRUNC`、同步和 `O_DIRECT`、`O_NOATIME` 加 `O_CLOEXEC|O_NOCTTY`，只接受普通文件和 FIFO（其余 `ENOSYS`，core 退回共用），只读挂载上的普通文件以写方式打开答 `EROFS`，然后打开它自己的 `/proc/self/fd/<收到的 fd>`：宿主内核按那个文件的权限裁决，所以 worker 得到的不会多于它本来就持有的文件。它没有名字，所以列在请求关卡的“无名操作”里（漏了它时 broker 一律 `EACCES`）。CBMC 的 broker 证明没有为它加约束。在 Linux 6.18 x86-64 上验证过：`--root /`（broker）、`--debug no-seccomp` 和 Alpine 根（Landlock）三种模式下第二次打开 `/proc/self/exe` 都从文件开头读。
     - **x86-64 的 `fchownat` 原来是空操作。** 这不是笼子的问题：core 的 x86-64 系统调用表把 260 号写成直接返回 0（`core/syscall.c`；AArch64 的 54 号一直是对的），musl 的 `chown` 走 92 号所以 busybox 不受影响，glibc 和 coreutils 的 `chown` 走 `fchownat`，结果静默不生效。现在和 AArch64 一样交给 `KFILE_FCHOWNAT`；`tests/linux/cred.c` 的 `fchownat-root` 直接调用它。
     - **glibc 的 worker 在笼子里不能让 malloc 自己打开文件（2026-12-14）。** 发行的 worker 链接 musl，它的分配器不读文件；check K 的 UBSan worker 用 clang 和 glibc 构建（`CC=clang`），glibc 的 malloc 在一个线程要建第九个以上 arena 时读 `/sys/devices/system/cpu/online` 数 CPU（`arena_get2`，2.39 起用 `__get_nprocs`），在一个非主 arena 的堆第一次收缩时读 `/proc/sys/vm/overcommit_memory`（`check_may_shrink_heap`）。没有 Landlock 时 `openat` 不在 worker 白名单里，进程被 `SIGSYS` 杀掉（审计日志 `syscall=257`）：K-ubsan 里 `shadow-fork-blocked`、`shadow-smoke*`、`shadow-spawn` 和四个快照测试（快照线程第一次 malloc 时）都是这样失败的。`instance_run` 在起任何线程之前调用 `linux_syscall_filter_prepare_libc`（`host/linux/syscall_filter.h`），glibc 下 `mallopt(M_ARENA_MAX, 1)`：只用主 arena，既不数 CPU 也没有会收缩的 mmap 堆，fork 出的进程都继承这个设置；这和 musl 分配器的一把锁相当，只影响 glibc 构建的 worker。`GLIBC_TUNABLES=glibc.malloc.arena_max=4` 不够（还会建堆、读 overcommit），`arena_max=1` 才够，这是在本机（Linux 6.18 x86-64，glibc 2.39）用 `strace -f` 看到的。之前 `host_online_cpus` 不再用 glibc 的 `sysconf`（10f28fbc）是同一类问题。
- **后续（阶段 3）**：
  - 编写自动化跨平台红队逃逸回归测试并接入 `check_build.sh`；为 macOS Rosetta / Windows 增加原生逃逸回归记录。
