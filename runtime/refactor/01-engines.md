# 阶段 1：执行引擎划界，归档 Unicorn 路径

目的：每个平台的执行方式收敛成边界清楚的**引擎**，选择哪个引擎的逻辑只在一处；不再维护的 Unicorn 加 AOT 路径移到 `archive/exec-legacy/`。

## 决定：原地执行退役，guest 代码一律经翻译引擎执行

**项目负责人已改变决定。** 早先写在这里的"原地执行是必备能力，保留；退役方案已由项目负责人否决"不再成立。现在的决定是：在所有宿主上，guest 代码一律经翻译引擎（影子引擎）执行，原地执行退役。影子引擎的 AOT 模式后来也退役了，不留持久缓存（[05-engine.md](05-engine.md)"AOT 退役"）。理由：

- **原地执行没有安全点。** guest 指令直接在宿主 CPU 上跑，引擎无法让线程停在已知状态，所以快照和迁移（[11-snapshot.md](11-snapshot.md)）做不到。
- **它执行不了指令策略和 guest CPU 模型。** guest 看到并使用宿主的全部特性，同一程序在不同宿主上的行为就不一致；跨宿主一致性需要每条指令都经过翻译器（[05-engine.md](05-engine.md) 的指令策略和 CPU 模型）。
- **它让计划中的进程内沙箱无从实现。** 沙箱要求每条 guest 指令都经过翻译器：控制流完整性、内存限制、危险指令过滤，都只能在翻译时施加。
- **它唯一的好处是速度，而 x86-64 翻译器已接近原生。** fib 和紧循环与原生同速；qsort 0.90 秒对原生 0.62 秒；1 亿次函数指针调用 0.19 秒对原生 0.10 秒（[05-engine.md](05-engine.md)）。
- **Linux 的原地引擎早已因同样的理由退役**（[06-hosts.md](06-hosts.md)）。

退役前先盘点原地路径提供的每项能力，确认影子引擎有对应，没有的先移植。盘点见下文"原地执行能力盘点"。盘点后项目负责人决定在 macOS 和 Windows 上把原地执行全部删除，包括盘点时因影子引擎缺双映射 JIT 而列为阻塞的 macOS 路径 4；能移植的先移植（双映射代码的失效），性能经验记入 [05-engine.md](05-engine.md) 5.5 的后续。结果见"退役的进度"。

| 引擎 | 适用 | 做法 | 现在的实现 |
| --- | --- | --- | --- |
| shadow（影子翻译） | 所有宿主、所有 guest | 代码页对宿主只是数据，按页或按块翻译到影子区执行 | macOS：`fixed_native.c`（`macos/worker.c`）。Windows x64：`engine/shadow/x86_64*.c`（`windows/worker.c`）。Windows ARM64：`aarch64_worker.c`。Linux：`linux/shadow.c` |

原地执行（native）已在所有宿主上删除。下面的盘点描述删除前的原地路径。

## 原地执行能力盘点

逐项列出原地路径（macOS 的路径 1、3、4，Windows x64 的模式 (i)）提供的能力、所在位置（删除前的）、影子引擎在同一宿主上的对应和差距。"差距"一栏分功能和性能：功能差距先移植；性能差距把经验记在这里，供影子引擎以后借鉴。

### macOS（aarch64）

| 能力 | 原地路径的实现 | 影子引擎的对应 | 差距 |
| --- | --- | --- | --- |
| 运行静态 PIE | 路径 4：`install_program` → `map_image` → `enter_guest` | `fixed_native_install` 对非固定地址的程序同样装载（`load_interpreter_segments`）；从影子进程 `execve` 出来的静态 PIE 今天已经走这里 | 功能无。性能：真机上影子对原生的耗时**未测** |
| 带解释器的动态 PIE 用构建期 profile 原地执行（busybox、musl、Node、Python、rg/tmux/vim、bash/curl/zstd） | 路径 1：`rewrite_x18.py` 生成 `*_profile.h`，`install_program` 的 `ELF_RUNTIME_ALPINE` 分支、`install_x18`、`map_library`、`library_mmap`；只在 `build.sh` 给了 Alpine rootfs 时编进去 | 默认构建（不给 rootfs）里这些程序本来就走影子引擎 | 功能无：只是性能优化，且只在专门的 profile 构建里存在。经验：补丁点可以在构建期按文件摘要预先算好，启动时不扫描；影子引擎的 AOT 模式曾是同一思路的通用版本（按内容缓存整份翻译），已退役 |
| 固定地址 `ET_EXEC` 原地 rebase（`ELFRUN_NATIVE_REBASE=1`，实验） | 路径 3：`core/elf_rebase.c` 规划，`map_image` 打补丁，`replay_rebase_access`、`replay_rebase_pair` 和 `dispatch_fault` 里的分支在故障时重放旧地址的访问 | 固定地址程序默认就走影子引擎：低 4 GiB 窗口加 `fixed_bias`，翻译时改写地址（`redirect_low_window`） | 功能无（环境变量打开的实验路径） |
| guest 申请可执行映射（`mmap`/`mprotect` 带 `PROT_EXEC`） | 只有匿名内存可以，且要有代码缓存（`can_protect` 里的 `guest_code_available`），区域带 `GUEST_SHADOW_EXEC`，由 `guest_code.c` 在代码缓存里执行；文件映射和镜像内的改动多数返回 `EACCES` | 任意映射都可以：宿主上只读、不可执行（`core/mm/mm.c` 的 `host_access`），翻译时读 | 影子更强 |
| guest 生成或修改代码（匿名 RWX 内存，V8、JSC 的常规方式） | `guest_code.c`：每条 guest 指令 8 个字的槽，16 KiB 页的写监视，代码代次；宿主作用域 `guest_code_host_enter/leave/block/unblock` | `fixed_native.c`：16 KiB 页的写监视（`arm_watch`、`handle_write_watch_fault`），可写页翻译时留快照，重译时比对（`aarch64_page_same_source`）；宿主作用域 `fixed_native_host_*`。Bun/JSC 今天就在影子引擎上跑（`tests/elf-runtime/bun_jsc.py`） | 功能无。性能见下文"JIT 改写代码的代价" |
| **双映射 JIT**：同一个 memfd 映射两次，经 RW 别名写代码、经 RX 别名执行 | `guest_jit.c`：`guest_jit_memfd`、`guest_jit_map` 建两个只读宿主视图加一个 RW 后备映射；guest 对 RW 别名的写在故障里经后备映射重放（`guest_jit_store`、`replay_jit_store`），不解除 16 KiB 保护；执行时按 4 KiB 子页发布带版本的代码槽，正在执行的旧版本被持有直到调用返回（`guest_jit_retain/release`）；`entry.S` 的 veneer 把 `BLR` 改走 `guest_jit_dispatch`。`darwin_guest.c` 里 12 处 `guest_jit_*`/`guest_code_available` 是这条路径的入口（`map_guest`、`change_guest_memory`、`mremap_guest`、`mprotect`、`munmap`、`memfd_create`），`darwin_file.c` 两处（写和 `ftruncate`） | 盘点时**没有**：RX 别名对 guest 不可写，被当成不可变页（按摘要缓存、可以直接回填跳转），写只发生在另一个地址的 RW 别名上，那里没有翻译，也没有写监视，于是继续执行旧翻译。在 Linux x86-64 worker 上实测（影子和 AOT 引擎都是）：同一文件经 RW 写入 `mov eax, 41; ret` 再改成 42，经 RX 调用两次得到 41、41，原生得到 41、42 | **已移植**（见"退役的进度"）：x86-64 引擎和 `fixed_native.c`；Windows ARM64 的 `aarch64_worker.c` 没有。原地路径本身也有限制：只支持一个后备对象、一个 16 KiB 页，只在静态 PIE 上可用 |
| syscall 入口 | `syscall_entry.c`、`entry.S`：把 `svc #0` 改成跳到每个调用点的跳板，热路径在线程内完成，冷路径和 vDSO 经 `SYSCALL_TRAP`（`brk`）进信号处理函数 | 翻译器把 `svc` 译成调用 `aarch64_shadow_handle_syscall`，不经信号 | 功能无。性能未在真机对比 |
| 线程指针 `TPIDR_EL0` | 读写改成 `brk` 陷阱，在信号处理函数里模拟（`TLS_READ_TRAP`、`TLS_WRITE_TRAP`） | Darwin 不用 `TPIDR_EL0`（用 `TPIDRRO_EL0`），翻译代码直接读写它 | 功能无 |
| `x18` | Darwin 保留 `x18`：profile 把 guest 对 `x18` 的使用改成访问 TSD 槽的桩（`install_x18`、`bind_x18`）；没有 profile 的静态 PIE 必须用 `-ffixed-x18` 编译 | 翻译器把 guest 的 `x18` 虚拟化在线程状态里（`virt_x`），任何程序都可以用 `x18` | 影子更强 |
| `CTR_EL0` 和缓存维护指令 | `capture_signal`：`GUEST_CODE_CTR_TRAP` 返回固定值；`SIGILL` 里把 `DC`/`IC` 换成 `guest_code_cache_instruction` 的结果 | 翻译器处理 `DC`/`IC`（`shadow_emit.c`）和系统寄存器（`arch/aarch64/insn_isa.c`） | 功能无 |
| 信号和故障 | `capture_signal` 接 `SIGTRAP`、`SIGILL`、`SIGSEGV`、`SIGBUS`、`SIGUSR1`；guest 的信号只在系统调用时取（`DarwinSignalEngine.interrupt` 为 NULL，靠 `SIGUSR1` 恢复执行）；guest 自己的内存错误一律 `_exit(128 + 信号)`，不交给 guest 的处理函数（`dispatch_fault`） | `fn_signal_handler`：故障时恢复精确的 guest PC，guest 有处理函数就投递（`kernel_signal_post` 加异步信号跳板）；`interrupt_guest` 把运行中的线程引到安全点取信号 | 影子更强 |
| 建线程 | `clone_thread`：只接受线程式的 `clone` 标志，子线程从保存的 Darwin 上下文开始 | `fn_clone_thread`、`fn_thread_start` | 功能无 |
| `fork` | 进程只有一个线程才允许；JIT 后备或代码缓存激活时返回 `EBUSY`；子进程只改 tid | `aarch64_shadow_handle_syscall` 的 `case 220`：子进程重建代码银行 | 影子更强 |
| `execve` | 原地到原地、原地到影子（1.4） | 影子到影子（`fixed_native_reset`、`fixed_native_set_pending_exec`） | 功能无 |
| 诊断计数 | `elfrun jit ...`、`elfrun code stats/watch/storage/publish`、`elfrun syscall stats` | `elfrun fixed_native pages=...`、`elfrun translated RWX writes=... shared_drops=...` | 前一组和读它们的断言随原地路径删除 |
| 只测原地路径的用例 | `suite.py`：`rewrite.jit-alias-macos`、`rewrite.jit-cross-thread-macos`（`--jit-probe`，夹具 `jit_alias_macos.c` 加 `jit_alias.c`）、`syscall.veneer-aarch64`（`syscall_entry_aarch64.S`）、`loader.native-rebase-arm64`（`native_rebase_aarch64.S`）、`rewrite.elf-jit-hot-aarch64`，以及 `rewrite.elf-jit-*`、`node.v8-jit-aarch64` 里读上一行原地计数的断言；构建检查 H（profile 选项） | 双映射的 guest 用例 `rewrite.elf-jit-alias-aarch64`、`rewrite.elf-jit-inflight-aarch64`（`jit_alias_aarch64.S`）留下，在影子引擎上运行（只断言 guest 看到的结果） | 全部删除，检查 H 也删除 |

### Windows x64 模式 (i)

| 能力 | 模式 (i) 的实现 | 影子 worker 的对应 | 差距 |
| --- | --- | --- | --- |
| 运行 ELF | 只运行构建期 profile 列出的文件（`windows/build.py` 用 objdump 生成 `static_profile.h`，`find_profile` 按 SHA-256 匹配），其余一律 `ENOEXEC` | 任何 x86-64 ELF | 影子更强 |
| `syscall` | 改成 `ud2`，向量化异常处理函数 `handle_trap` 切到分派栈调用 `handle_syscall` | 翻译器识别 `syscall` | 功能无 |
| `%fs:` 访问（TLS） | profile 列出每条，改成 `ud2`，`emulate_fs` 模拟 10 种指令形式 | 翻译器改写 `fs:` 访问（`emit_fs_rewritten`） | 功能无 |
| vDSO | `GUEST_VDSO_X86_UD2`，页可执行 | `GUEST_VDSO_X86_SYSCALL`，页只读 | 功能无 |
| guest 代码生成 | 可执行映射在宿主上也可执行，guest 生成的代码直接跑，但其中的 `syscall`、`%fs:` 不在 profile 里，执行到就出错；双映射 JIT 在这里能工作 | 写监视加失效；双映射 JIT 有上面同样的差距 | 无可用能力损失：模式 (i) 只能运行 profile 里的文件，它们都不用双映射（Node 的 V8 在 Linux x86-64 上用匿名内存）；仓库里的 x86-64 双映射夹具（`guest-jit-update-x86_64.S`、`guest-jit-threaded-x86_64.c`）没有接进任何运行器 |
| 线程、信号、kick、`fork`、快照、控制通道、CPU 基线、指令策略 | 线程有；没有 kick（计算中的线程挡住 `execve`）；`fork` 不可用（guest 栈在 Windows 线程栈里）；拒绝 `--restore`、`--control`、`--cpu`、`--insn-policy` | 全部有 | 影子更强 |
| 速度 | 原生速度 | x86-64 翻译器接近原生（上文数字） | 性能差距小 |

### JIT 改写代码的代价（性能经验）

影子引擎处理自修改代码的方式是：可写的代码页（16 KiB）翻译后设成只读；guest 写它时故障，解除保护、驱逐该页的翻译；下次执行到时整页重译，靠快照比对决定能否复用。对频繁改写代码的 JIT（V8、JSC 打补丁的内联缓存、Bun），每次"写一处再执行"的交替都是一次故障加一次整页重译。原地路径的双映射做法给出了几个可以借鉴的办法：

- **不解除保护，经另一个视图重放写入。** `guest_jit_store` 解码故障的存储指令，经 RW 后备映射写入，页保持受保护，下一次写照样被看见，没有"解除保护、重新武装"的来回。
- **按 4 KiB 子页发布，带版本。** 一页里只有改过的子页重新发布；旧版本被正在执行它的线程持有，调用返回后才回收（`guest_jit_retain/release`），所以不需要停下其他线程。
- **对 RX 别名按对象而不是按地址失效。** 原地路径用设备号和 inode 认出同一个后备对象。影子引擎现在的移植（"退役的进度"）不认对象：有共享可执行代码时，写任何可写共享映射都丢弃全部共享代码。按对象记录别名是它的后续。

前两条和按对象的失效都是性能上的改进，不影响正确性，记为 [05-engine.md](05-engine.md) 5.5 的后续，这次没有移植：它们都要改两种架构的写故障路径（解码存储指令、子页版本），不是小而明确安全的改动。

## 退役的进度

| 部分 | 结果 |
| --- | --- |
| Windows x64 模式 (i) | **已删除。** 没有影子 worker 缺少的可用能力（上表）。`windows/worker.c` 只剩影子引擎（当时还有 AOT 模式，后来退役），`ELF_RUNTIME_X86_SHADOW` 删除；只有一个 Windows x64 构建 `windows/build_x86_64.sh`，产出 `elfrun.exe` 和 `elfrun-engine-test.exe`；`windows/build.py` 只构建测试夹具、打包 rootfs，再调用它构建 worker；检查 F 删除 |
| Windows ARM64 | 本来只有影子引擎（`aarch64_worker.c`），不变 |
| macOS 路径 1（构建期 profile）和路径 3（原地 rebase） | **已删除。** 两者在默认构建里都不存在或不生效，对应的程序默认就走影子引擎；删除只去掉专门的 profile 构建和一个实验环境变量。`rewrite_x18.py`、`core/elf_rebase.c`、`build.sh` 的 rootfs 参数、检查 H 随之删除 |
| 双映射 JIT 的正确性 | **已移植到影子引擎。** 从共享可执行映射（`GUEST_SHARED`）翻译的代码不算不可变；翻译时把所有可写共享映射在宿主上设成只读，guest 写任一个时（写故障）放开保护并丢弃全部共享代码；任何 guest 内存变化（`ExecHooks.invalidate`）同样丢弃，新的共享映射调用 `exec_invalidate`。没有共享可执行代码的程序不受影响，热路径不变。x86-64：`engine/shadow/x86_64.c` 的 `arm_shared_locked`、`drop_shared_locked`，用例是 `tests/linux/smoke.c` 的 `code-dual-mapped`（经 RW 写入 41、42、43，经 RX 调用三次，影子和 AOT 都通过；改动前得到 41、41、41）。aarch64：`macos/fixed_native.c` 同一方案（"Mirror:" 注释互指），宿主写区间（`host_enter`、`host_unblock`）先放开保护；`darwin_guest.c` 给共享映射加 `GUEST_SHARED`。**只编译过**，`jit_alias_aarch64.S` 的两个用例要在 Apple Silicon 上跑。Windows ARM64 的 `aarch64_worker.c` 没有移植。剩下的差距见 [90-known-defects.md](90-known-defects.md)"原地执行退役之后" |
| macOS 路径 4（静态 PIE 原地执行）及 `guest_code.c`、`guest_jit.c`、`syscall_entry.c`、`entry.S`、`jit_alias.c`、`code_dispatch.h`、`jit_dispatch.h` | **已删除**（项目负责人的决定）。静态 PIE 和其他程序一样走影子引擎；`macos/worker.c` 只剩启动和 `execve` 时装入影子引擎，`select_engine` 删除。`darwin_guest.c`、`darwin_file.c` 不再有 `guest_code_*`、`guest_jit_*`：可执行映射不再限于匿名内存，`mprotect`、`munmap`、`mremap`、`memfd_create` 不再特殊处理 JIT 后备对象。只测原地路径的用例和断言（`rewrite.jit-alias-macos`、`rewrite.jit-cross-thread-macos` 和 `--jit-probe`、`syscall.veneer-aarch64`、`rewrite.elf-jit-hot-aarch64`，以及读 `elfrun jit`、`elfrun code` 计数的断言）一并删除；`build.sh` 不再有 JIT 探针构建 |
| 同一处的死代码 | **已删除。** `core/host_hal.h` 的 `HostHal` 和 `windows/win_hal.c` 里没有调用方的函数（`windows_host_hal` 表和它的三个函数、`windows_kernel_fd_iov`、`fcntl`、`ioctl`）；`ExecHooks.translates_all`（每个后端都只从翻译执行，`core/mm/mm.c` 不再看它）；`GUEST_SHADOW_EXEC`；`fixed_native_active`；声明桩里的 `mach_vm_remap` |

## 退役前：macOS 的五条路径和 Windows x64 的两种模式

本阶段开始时的记录，行号是当时的。现在 macOS 只剩路径 5，Windows x64 只剩影子 worker（上文"退役的进度"）。

| 编号 | 路径 | 入口 | 何时被选中 | 现在 |
| --- | --- | --- | --- | --- |
| 1 | profile 改写 | `install_program` 里的 `#ifdef ELF_RUNTIME_ALPINE` 分支 | 带解释器的动态 PIE，且程序和 musl 的 SHA-256 都命中构建期生成的 profile | 已删除 |
| 2 | Unicorn 加 AOT | `fixed_elf_install`、`fixed_elf_run` | 固定地址 `ET_EXEC`，且链接了 Unicorn | 已归档（1.3） |
| 3 | native rebase | `map_image` 里的 rebase 分支 | 静态 `ET_EXEC`，设置了 `ELFRUN_NATIVE_REBASE`，且 rebase 规划成功 | 已删除 |
| 4 | 原地原生执行 | `install_program` → `map_image` → `enter_guest` | 不带解释器的静态 PIE | 已删除 |
| 5 | 影子引擎 | `fixed_native_install`、`fixed_native_run` | 其余一切，以及从路径 5 里 `execve` 出来的任何程序 | shadow |

Windows x64 原来由 `ELF_RUNTIME_X86_SHADOW` 在编译期分成两个可执行文件：(i) `windows/build.py` 构建的静态 profile 陷阱改写 worker（构建期用 objdump 找出受支持 ELF 里的 `syscall` 和 `%fs:` 指令，运行时改成 `ud2`，由 `handle_trap` 模拟；回归套件当时只运行它），(ii) `windows/build_x86_64_shadow.sh` 构建的影子 worker。(i) 已删除，(ii) 的构建改名为 `windows/build_x86_64.sh`。

## 步骤

### 1.1 引擎选择集中到一处

**状态：已完成，后来随原地执行退役删除。** 只剩影子引擎后不再需要选择。下面是当时的设计。

**做什么。** macOS 现在在三处各自决定走哪条路径：`prepare_program`（设置 `use_shadow`、`rebased`、`rewrite`）、`main`（`worker.c:1525-1549`）、`replace_program`（`worker.c:1416-1464`），外加 `use_fixed_native()` 和 `fixed_native_active()` 的组合判断。改为：

```c
typedef enum { ENGINE_NATIVE, ENGINE_SHADOW } EngineKind;
// 只看程序本身和当前引擎，不看构建开关以外的任何状态。
static EngineKind select_engine(const InputProgram *input, EngineKind current);
```

`main` 和 `replace_program` 都只调用它，再按结果分派到 native 的 `install_program` 或 shadow 的 `fixed_native_install`。选择规则保持现状，写成函数顶部的一张注释表：

| 程序 | 当前引擎 | 结果 |
| --- | --- | --- |
| 任意 | shadow | shadow（影子引擎不能把进程交还原地执行，见下） |
| 动态 PIE，无匹配 profile | native 或启动 | shadow |
| 动态 PIE，程序和 musl 的 profile 都匹配 | native 或启动 | native |
| 固定地址 `ET_EXEC`，设置了 `ELFRUN_NATIVE_REBASE` 且规划成功 | native 或启动 | native（rebase） |
| 其他固定地址 `ET_EXEC` | native 或启动 | shadow |
| 静态 PIE | native 或启动 | native |

"shadow 不能切回 native"是现状的限制，不是设计要求：影子引擎激活后进程的线程状态、信号处理都由它持有。阶段 5 的 `Engine.reset` 之后可以重新评估。

**不改行为。** 只是把分散的判断合并。`InputProgram.use_shadow` 删除，改用返回值。

**完成标准。** `worker.c` 里除 `select_engine` 外没有任何按程序类型或环境变量选择引擎的判断；`main` 和 `replace_program` 只按它的返回值分派。`fixed_native_install` 仍有三个调用点（启动、shadow 内部的 `execve`、native 到 shadow 的 `execve`），它们装载的引擎相同，只是时机不同。

### 1.2 定义执行后端钩子，解开 `guest_code` 的转发

**状态：已完成。** 只把直接调用换成间接调用，不改行为。

**接口。** `core/task/exec_hooks.h`、`core/task/exec_hooks.c`（清单 `core` 节）：

```c
typedef struct ExecHooks {
    void (*invalidate)(uint64_t start, size_t size);  // guest 内存内容或权限变了
    void (*host_block)(void);                         // 当前线程将在宿主里阻塞（持进程锁）
    void (*host_unblock)(void);
    int (*thread_signal_pending)(void);               // 后端自己持有、内核信号状态还看不到的线程信号
    int translates_all;                               // guest 代码只从翻译结果执行
} ExecHooks;
void exec_hooks_set(const ExecHooks *hooks);          // NULL 恢复空操作
const ExecHooks *exec_hooks(void);
// 调用方用 exec_invalidate()、exec_host_block()、exec_host_unblock()
```

与早先草稿的差别，以及原因：

- **没有 `host_enter`、`host_leave`。** 它们只在后端自己的 syscall 分发里调用（`worker.c` 的 `dispatch_syscall`、`fixed_native.c` 的分发），内核层从不调用，不属于后端对内核的接口。
- **增加了 `thread_signal_pending` 和 `translates_all`。** `darwin_guest.c` 原来直接调用 `fixed_native_has_thread_pending()`（三处阻塞等待）和 `fixed_native_active()`（`is_translated_memory`），不收进钩子就去不掉对 `fixed_native.h` 的依赖。前者在阶段 2 移入任务的信号状态，后者在阶段 5 成为 `Engine` 的能力标志。（`thread_signal_pending` 已删除：线程信号在 `KernelTask` 的队列里。）

**注册时机：后端激活时，而不是在 `main` 里注册一次。** macOS 的执行路径会在运行时切换：路径 1 到 4 的进程 `execve` 时可以进入 `fixed_native_run`（`worker.c` 的 `replace_program` 和 `run_guest`）。所以：

- `worker.c` 的 `main` 先注册 `guest_code_exec_hooks`（`guest_code.c`）。
- `fixed_native_run` 在置 `engine.active = 1` 的地方注册自己的钩子。此时进程只有一个 guest 线程（`execve` 的前提），注册不需要同步。
- 原来两处失效都无条件调用，现在只调用当前后端的。这与原行为一致：切到 `fixed_native` 之前 `remove_program` 已经调用 `guest_code_reset`，`guest_code_invalidate` 在 `code.entries` 为 0 时什么也不做。
- Windows x64 影子引擎在 `x86_shadow_init` 里注册。`windows/worker.c` 里六处 `x86_shadow_invalidate_range` 改为 `exec_invalidate`。`x86_shadow_invalidate_range` 不再导出。（当时的模式 (i) 不注册钩子；它已随原地执行退役删除。）
- Windows ARM64 不改：`aarch64_worker.c` 的 `invalidate_range_locked` 是同一文件里引擎自己的调用，内核层不经过它。阶段 5 把引擎拆出时再接入。

`fixed_native.c` 的 `invalidate`、`host_*`、`has_thread_pending` 改为 `static`，只经钩子表暴露；`guest_code.c:208-224` 的转发删除。

**结果。** `fd_events.c`、`guest_futex.c` 不再包含 `guest_code.h`；`darwin_guest.c` 不再包含 `fixed_native.h`。`darwin_guest.c` 当时仍包含 `guest_code.h` 和 `guest_jit.h`，随原地执行退役删除。原地执行退役后每个宿主只有一个后端，`translates_all` 也删除了。

**与目标架构的关系。** `ExecHooks` 是 `Engine` 接口（见 [ARCHITECTURE.md](ARCHITECTURE.md)）的前身。它现在是全局注册、无参数的，因为进程对象和线程对象要到阶段 2 才存在。后续演进：

| 阶段 | 变化 |
| --- | --- |
| 2.6 | 全局的 `exec_hooks()` 改为 `process->engine`，函数加上 `KernelTask *` 或 `KernelProcess *` 参数，改名为 `Engine`；`thread_signal_pending` 并入任务的信号状态后删除 |
| 4b、4d | 增加 `context_get`、`context_set`、`kick` |
| 5.2 | 增加 `load`、`run`、`reset`，实现移入 `engine/shadow/`（`translates_all` 已删除：每个后端都只从翻译执行） |

### 1.3 归档 Unicorn 加 AOT（路径 2）

**状态：已完成**（与 1.5 同一次提交）。`loader.fixed-arm64`、`app.claude-*` 改走影子引擎后尚未在 macOS 上运行。

只在设置 `ELFRUN_UNICORN` 的构建里存在，默认构建不包含，也不在回归套件的默认运行里。归档不需要真实宿主上的闸门。

**归档目录。**（`archive/` 后来整个删除，这里留作记录。）`archive/exec-legacy/`，保持原有相对结构（`runtime/...`、`tests/...`）。新增 `archive/exec-legacy/README.md`，写明：归档时的提交号、路径简介、当时的构建命令、"冻结状态，不保证能与当前代码一起编译"。

**移动的文件。**

| 文件 | 说明 |
| --- | --- |
| `macos/fixed_elf.c`、`fixed_elf.h`、`fixed_aot.c`、`fixed_aot.h` | Unicorn 执行和 AOT 缓存 |
| `macos/unicorn-2.1.4-block-budget.patch` | Unicorn 补丁 |
| `runtime/aot_cache.py`、`runtime/TRACE_COMPILATION.md` | AOT 工具和设计文档 |
| `tests/elf-runtime/fixtures/fixed_aot_aarch64.S` | 只被 AOT 用例使用（迁移时确认） |

**同步修改。**

| 文件 | 改动 |
| --- | --- |
| `macos/worker.c` | 删除 `ELF_RUNTIME_FIXED_ARM64` 分支和 `use_fixed_native()`（固定地址 `ET_EXEC` 一律走 shadow）；`prepare_program` 不再检查 `ELFRUN_FIXED_AOT` 和 `WORKER_AOT_EXPORT_ENV`；删除 "AOT pack requires..." 的错误 |
| `macos/process.h`、`process.c` | 删除 `WORKER_AOT_FD`、`WORKER_FIXED_AOT`、`WORKER_AOT_EXPORT`、`WORKER_HOT_TRACES`、`WORKER_FIXED_NATIVE` 及对应环境变量；`worker_spawn` 去掉 `aot_pack` 参数；`worker_open_aot_pack` 删除 |
| `macos/launcher.c` | 删除 `aot-pack` 子命令 |
| `macos/instance.c` | 选项掩码随 `process.h` 调整（顺带消除 `ELFRUN_FIXED_NATIVE=1` 下 `run --instance` 返回 `EINVAL` 的缺陷） |
| `runtime/build.sh` | 删除 `ELFRUN_UNICORN` 处理 |
| `tools/check_build.sh` | 检查 B 不再有"未检查"的文件 |
| `tests/elf-runtime/suite.py`、`bun_jsc.py`、`claude_startup.py` | 见 1.5 |

**完成标准。** `grep -rn 'ELF_RUNTIME_FIXED_ARM64\|ELFRUN_FIXED_AOT\|ELFRUN_AOT\|ELFRUN_FIXED_NATIVE\|ELFRUN_HOT_TRACES\|unicorn' runtime/ tests/` 只剩归档说明；交叉编译检查通过。

### 1.4 修正 native 到 shadow 的 `execve`

**状态：已完成（与 1.1 同一次提交），后来随路径 4 删除。** 读代码确认原来的问题不是"可能"而是必然：`exec_guest`（`darwin_guest.c`）在 `dispatch_syscall` 持有 `process_lock` 时调用 `replace_program`，而 `fixed_native_run` 在翻译入口前对同一把非递归锁加锁，所以从静态 PIE `execve` 一个没有 profile 的动态 PIE 会卡死。现在 `replace_program` 只装载，记下 `exec_engine = ENGINE_SHADOW`；`dispatch_syscall` 释放锁后 `siglongjmp(guest.completed, 2)`，由 `run_guest` 在主栈上调用 `fixed_native_run`。顺带：`exec_guest` 在 `execve` 成功后登记可执行文件和 `/proc/self` 信息的两步，原来在这条路径上被 `_exit` 跳过，现在会执行。`execve` 只在 `live_threads == 1` 时允许（`dispatch_syscall`），而主 guest 线程退出后宿主主线程仍计入 `live_threads`，所以执行 `execve` 的一定是主线程，`guest.completed` 指向 `run_guest`。

`replace_program`（`worker.c:1448`）在 native 引擎里处理 `execve` 时直接调用 `fixed_native_run`。这时它仍持有进程锁，并且运行在 64 KiB 的调度栈上，而 `fixed_native.c:1705` 会再次加锁（见 [90-known-defects.md](90-known-defects.md)）。当时路径 4 保留，所以正面修正；路径 4 删除后这段代码也不存在了。

**做什么。** `run_guest` 已经有一条从主栈进入影子引擎的路径（`outcome == 2`，`worker.c:1054`）。`replace_program` 选中 shadow 时只做 `fixed_native_install` 并记下入口，然后按 native 引擎完成 `execve` 的方式回到 `run_guest`（释放进程锁、离开调度栈），由那里调用 `fixed_native_run`。

**验证。** 需要 macOS：从静态 PIE `execve` 一个动态 PIE（无 profile），以及反复 `execve` 的用例。执行者没有 macOS 时只提交代码，在提交说明里写明未在 macOS 运行。

### 1.5 迁移测试和文档（只涉及路径 2）

**状态：已完成。** 删除的用例代码和文档段落原样放在 `archive/exec-legacy/`（`tests/elf-runtime/suite_excerpts.py`、`README.md`）。`loader.fixed-arm64` 去掉了 `UC_ERR_*` 断言和轨迹编译部分，其余断言不变；影子引擎的故障信息同样以 `elfrun: translated ARM64 stopped at` 开头。

| 用例（`suite.py` 行号） | 处理 |
| --- | --- |
| `loader.fixed-arm64`（1362）：断言里有 `UC_ERR_*` 字符串 | 改写为在影子引擎下运行同一个 ELF，去掉 Unicorn 专有断言 |
| `rewrite.fixed-aot-arm64`（1523） | 归档 |
| `app.claude-version-arm64`（1537）、`app.claude-install-arm64`（1340） | 保留，去掉 `--unicorn` 和 AOT 相关的环境变量与断言 |

`suite.py` 的 `--unicorn` 参数删除，`clean_environment` 里的 AOT 变量名删除。`bun_jsc.py`、`claude_startup.py` 同步清理。

| 文档 | 处理 |
| --- | --- |
| `runtime/README.md` 的 "Fixed-address AArch64 ELF on macOS"、"Load-time AOT"、"Offline packages and RocksDB" | 移到 `archive/exec-legacy/README.md`；固定地址 ELF 一节改写为"走影子引擎" |
| `runtime/README.md` | 新增一节"执行引擎"（原地执行退役后只说明影子引擎） |
| 根 `README.md`、`PERFORMANCE_HANDOFF.md`、`tests/elf-runtime/README.md` | 去掉指向 `TRACE_COMPILATION.md` 和 Unicorn 的内容，改指 `archive/exec-legacy/` |

## 本阶段完成后的状态

- macOS：只有影子引擎；内核层只经 `ExecHooks` 与引擎交互。
- Windows x64：只有影子 worker，失效经 `ExecHooks`。
- 不再有依赖 Unicorn 的源文件；交叉编译检查覆盖 `macos/` 下全部文件。
- native 到 shadow 的 `execve` 不再持锁跨栈进入影子引擎。
