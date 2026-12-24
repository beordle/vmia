# 60. 原生桥：x86-64 安卓镜像里只翻译应用的 arm64 库

状态（x86-64 Linux 宿主，2026-12-22）：**第 0 步、第 1 步做完了。**

- 第 0 步：设备 `/dev/vmia-isa` 的三个请求、worker 里与引擎外壳分开的 AArch64 执行器、ARM 模式的 `svc` 进
  AArch64 的表、`hvc`/转发/信号/故障四种退出；`tests/linux/isa_call.c`（检查 L）、`tests/core/test_isa_dev.c`
  （检查 E）。往返耗时在第 13 节第 2 条。
- 第 1 步：桥库（`runtime/guest/bridge/`）、生成器（`tools/gen_bridge.py`）、两个构建脚本
  （`tools/build_guest_bridge.sh`、`tools/build_android_bridge.sh`）。不要安卓的检查是 `tests/linux/isa_bridge.c`
  （检查 L）；安卓上，`tests/android/run_bridge.sh` 在 x86-64 ReDroid 10 上装一个只带 arm64 库的 APK，
  `am instrument` 的输出与 arm64 镜像上的逐字相同。**只有进程的主线程能进 ARM 代码**：别的线程调原生方法得
  Java 异常，ARM 代码建线程得 `EAGAIN`，装信号处理函数得 `ENOSYS`，都写日志。
- 第 2 步以后（线程、ARM 的信号处理函数、门库、`NativeActivity`）只有设计。

做的时候与设计不同的地方记在第 14 节的"第 0 步""第 1 步"。VMIA 一侧的每句话都读自源码并注明文件；安卓一侧
读自 AOSP `android-10.0.0_r47` 的源码并注明路径。没有试过的全部列在第 16 节。

相关文档：安卓需要的内核语义见 [43-android-devices.md](43-android-devices.md)；同一进程里另一种 ABI 的先例是
[57-ia32.md](57-ia32.md) 和 [58-aarch32.md](58-aarch32.md)；放进 rootfs、经设备与 VMIA 配合的 guest 组件的
先例是 [42-gles.md](42-gles.md)。

## 1. 目标和预期收益

x86-64 宿主上要跑只带 arm64 原生库的安卓应用。现在的做法是跑整个 arm64 镜像：framework、ART、
system_server、SurfaceFlinger 和应用的全部代码都经 IR JIT 翻译（`worker/linux_x86_64.c` 的 `a64_jit_*`，
`worker/cross_aarch64_elf.c`）。

本文的做法：跑 x86-64 镜像，系统部分在同架构的 shadow 引擎上（`engine/shadow/x86_64.c`）；应用的 Java 代码
由镜像自己的 dex2oat 编成 x86-64；**只有应用自带的 arm64 `.so` 和它用的 ARM bionic 经 IR JIT 翻译**。
两种代码在同一个进程、同一个线程里交替执行，交界处是安卓自己的 NativeBridge 接口。

量过的事实（协调会话给的数字，同一台机器，本文没有复测）：

| 镜像 | 开机到 `sys.boot_completed` |
| --- | --- |
| arm64 ReDroid 10，全部翻译 | 54 秒 |
| x86-64 ReDroid 10，shadow 引擎 | 16 秒 |

估计（没有量过，第 12 节的第 0、3 步来量）：

- 开机和系统界面与 x86-64 镜像相同，因为没有应用时桥库只被 zygote `dlopen` 一次。
- 应用的 Java 代码、framework、绘制都是 x86-64；只有进入应用的 `.so` 之后才是翻译的速度。
- 新增的开销是两种模式之间的穿越（一次 JNI 调用至少两次）。一次穿越是一个系统调用加八百多字节状态的
  拷入拷出，估计在微秒量级；频繁做小 JNI 调用的应用会被它主导。

不做什么：

- 不重新编译 AOSP。文件叠加在原装 x86-64 镜像上；ARM 的 linker、libc、libm、libdl、libc++ 等取自 arm64
  镜像，原样使用。
- 第一版只做 arm64-v8a。只带 armeabi-v7a 库的应用不在内（第 15 节第 3 条）。
- 桥是加速器，不是 Linux 语义的一部分：没有它，同一个镜像照常开机，x86 应用照常运行，ARM 应用在加载库
  时失败，与一台没有桥的 x86 设备相同（第 9 节）。

## 2. 安卓一侧的接口（Android 10，读自源码）

### 2.1 桥库怎样被装入

- zygote 启动 ART 时读属性 `ro.dalvik.vm.native.bridge`，非 `"0"` 时作为 `-XX:NativeBridge=` 传给运行时
  （`frameworks/base/core/jni/AndroidRuntime.cpp`，`property_get("ro.dalvik.vm.native.bridge", ...)`）。
- `Runtime::Init` 调 `LoadNativeBridge`（`art/runtime/runtime.cc`；`art/runtime/native_bridge_art_interface.cc`）：
  `system/core/libnativebridge/native_bridge.cc` 先检查文件名（`NativeBridgeNameAcceptable`：首字符是字母
  或数字，其余是字母、数字、`.`、`_`、`-`），再 `dlopen(名字, RTLD_LAZY)`，取符号 `NativeBridgeItf`
  （一个 `NativeBridgeCallbacks`），并要求 `isCompatibleWith(NAMESPACE_VERSION)`，即**版本至少为 3**，否则
  "Unsupported native bridge interface" 并关闭。
- 版本枚举（同文件）：2 信号、3 命名空间、4 vendor 命名空间、5 runtime 命名空间。`libnativeloader`
  （`system/core/libnativeloader/native_loader.cpp`）用 `NativeBridgeGetExportedNamespace`，它只在版本 5 时
  调 `getExportedNamespace`。所以桥库报**版本 5**。
- zygote fork 出应用进程时（`frameworks/base/core/jni/com_android_internal_os_Zygote.cpp`，`SpecializeCommon`）：
  `use_native_bridge = !is_system_server && instruction_set 有值 && NativeBridgeAvailable() &&
  NeedsNativeBridge(instruction_set)`；`NeedsNativeBridge` 是指令集名字与本进程的 `ABI_STRING` 不同。成立时
  `MountEmulatedStorage(..., use_native_bridge, ...)`，再调 `PreInitializeNativeBridge(app_data_dir, isa)`：
  记下 `<app_data_dir>/code_cache`，并把 `/system/lib64/<isa>/cpuinfo` 绑定挂载到 `/proc/cpuinfo`
  （失败只警告）。
- 子进程里 `ZygoteHooks` 的 `nativePostForkChild`（`art/runtime/native/dalvik_system_ZygoteHooks.cc`）：应用的
  指令集不是 `kRuntimeISA` 时动作是 `kInitialize`，否则 `kUnload`。`Runtime::InitNonZygoteOrPostFork` 据此
  `InitializeNativeBridge(env, isa)` 或 `UnloadNativeBridge()`。初始化调桥的 `initialize(runtime_cbs,
  code_cache 目录, isa)`，再用 `getAppEnv(isa)` 的返回值改写 `Build.CPU_ABI`、`CPU_ABI2`、`os.arch`
  （`native_bridge.cc` 的 `SetupEnvironment`）；版本不低于 2 时对每个信号问 `getSignalHandler`，非空的经
  `AddSpecialSignalHandlerFn` 挂进 sigchain（带 `SIGCHAIN_ALLOW_NORETURN`）。
- 所以：**桥库在 zygote 里只被装入，不初始化**；初始化发生在应用进程自己的主线程上，一个进程一次。
  x86 应用的进程会把桥卸载。

### 2.2 `NativeBridgeCallbacks`（`system/core/libnativebridge/include/nativebridge/native_bridge.h`）

| 成员 | 版本 | 桥要做的 |
| --- | --- | --- |
| `initialize(runtime_cbs, private_dir, isa)` | 1 | 打开设备、起 ARM 一侧（第 6 节） |
| `loadLibrary(path, flag)` | 1 | ARM 的 `dlopen` |
| `getTrampoline(handle, name, shorty, len)` | 1 | ARM 的 `dlsym`，再给一个 x86 可调用的入口（第 7.2 节） |
| `isSupported(path)` | 1 | 读 ELF 头：`EM_AARCH64` |
| `getAppEnv(isa)` | 1 | `os.arch=aarch64`、`cpu_abi=arm64-v8a` |
| `isCompatibleWith(version)` | 2 | 探测设备（第 9 节），版本不高于 5 |
| `getSignalHandler(signal)` | 2 | 第 5.3 节 |
| `unloadLibrary`、`getError` | 3 | ARM 的 `dlclose`、`dlerror` |
| `isPathSupported(path)` | 3 | 目录里有 arm64 的库 |
| `initAnonymousNamespace`、`createNamespace`、`linkNamespaces`、`loadLibraryExt` | 3 | 头文件写明它们分别是 linker 的 `android_init_anonymous_namespace`、`android_create_namespace`、`android_link_namespaces`、`android_dlopen_ext` 的对应物：原样转给 ARM linker |
| `getVendorNamespace` | 4 | Android 10 不再用（头文件注释） |
| `getExportedNamespace(name)` | 5 | ARM 的 `android_get_exported_namespace` |

运行时给桥的回调 `NativeBridgeRuntimeCallbacks`：`getMethodShorty(env, mid)`、`getNativeMethodCount`、
`getNativeMethods`（`art/runtime/native_bridge_art_interface.cc`；注释说明前者用于 `CallXXXMethod` 的变参，
后两者用于 `UnregisterNatives` 时销毁入口）。

### 2.3 谁调 `getTrampoline`

- ART 找原生方法的实现（`art/runtime/jni/java_vm_ext.cc`，`SharedLibrary::FindSymbol`）：库需要桥时调
  `NativeBridgeGetTrampoline(handle, 符号名, shorty, len)`，返回值作为方法的 JNI 入口。
- `JNI_OnLoad` 也经同一条路取，shorty 为空（同文件的 `LoadNativeLibrary`：`FindSymbol("JNI_OnLoad", nullptr)`），
  然后以 `int(*)(JavaVM*, void*)` 调用。所以桥要认名字：`JNI_OnLoad`、`JNI_OnUnload`。
- `NativeActivity`（`frameworks/base/core/jni/android_app_NativeActivity.cpp`，`loadNativeCode_native`）：
  `needs_native_bridge` 时 `NativeBridgeGetTrampoline(handle, funcStr, NULL, 0)`，结果当
  `ANativeActivity_createFunc` 调。`ANativeActivity_onCreate` 的参数是结构体指针，里面有一张回调表
  （`frameworks/native/include/android/native_activity.h`），所以它也要按名字特别处理（第 7.4 节）。
- 应用自己用 `RegisterNatives` 登记的方法不经过 `getTrampoline`：ARM 代码把 ARM 函数指针交给 JNI，桥的
  JNI 转换层要在那里造入口（第 7.3 节）。

### 2.4 ABI 的选择

- `Build.SUPPORTED_ABIS` 来自 `ro.product.cpu.abilist`，64 位的来自 `ro.product.cpu.abilist64`
  （`frameworks/base/core/java/android/os/Build.java`）。包管理器安装时按这张表在 APK 的 `lib/<abi>/` 里选
  （`frameworks/base/core/java/com/android/internal/content/NativeLibraryHelper.java`，`findSupportedAbi`、
  `copyNativeBinariesForSupportedAbi`）。
- zygote 能起哪些 ABI 的应用由它自己的表决定：64 位的 `app_process` 读 `ro.product.cpu.abilist64`
  （`frameworks/base/cmds/app_process/app_main.cpp`，`ABI_LIST_PROPERTY`），`ZygoteProcess.openZygoteSocketIfNeeded`
  按 ABI 选 zygote，都不认就抛 "Unsupported zygote ABI"。
- 应用的 dex 代码编成什么：`InstructionSets.getDexCodeInstructionSet`
  （`frameworks/base/services/core/java/com/android/server/pm/InstructionSets.java`）读
  `ro.dalvik.vm.isa.<库的指令集>`，非空时用它。ABI 到指令集的映射在
  `libcore/libart/src/main/java/dalvik/system/VMRuntime.java`（`arm64-v8a` → `arm64`）。

于是镜像要加的属性（第 9 节）：

```
ro.dalvik.vm.native.bridge=libvmia_bridge.so
ro.product.cpu.abilist=x86_64,x86,arm64-v8a
ro.product.cpu.abilist64=x86_64,arm64-v8a
ro.dalvik.vm.isa.arm64=x86_64
```

`x86_64` 排在前面：同时带两种库的应用用 x86-64 的，不经过桥。

### 2.5 bionic 的线程和启动（`bionic/libc/bionic/`、`bionic/linker/`）

- `pthread_create.cpp`：`__allocate_thread` 分配栈和静态 TLS，然后
  `clone(__pthread_start, child_stack, CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD |
  CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID, thread, &thread->tid, tls,
  &thread->tid)`。
- `pthread_exit.cpp`：分离的线程先 `__set_tid_address(nullptr)`，再 `_exit_with_stack_teardown`（解除自己栈的
  映射后 `exit`）；其余的直接 `__exit(0)`。
- `__libc_init_main_thread.cpp`：主线程的 TCB 由 linker 在自己启动时建立（`__libc_init_main_thread_early`
  用 `__set_tls`，`_late` 调 `__set_tid_address(&main_thread.tid)`）。这几个函数标着
  `__BIONIC_WEAK_FOR_NATIVE_BRIDGE`，但 `bionic/libc/private/bionic_defs.h` 的注释说这个标记是给"可能要被
  桥替换的符号"用的；原装 arm64 镜像里的 bionic 是否把它们编成弱符号没有核对，本设计不依赖替换它们。
- `linker_main.cpp`：`__linker_init(raw_args)` 从初始栈取 `argc/argv/envp/auxv`（`KernelArgumentBlock`），
  用 `AT_BASE`、`AT_PHDR`、`AT_PHNUM`、`AT_ENTRY`；可执行文件的路径和 `stat` 取自 `/proc/self/exe`；
  出错时 `__linker_error` 调 `_exit`。配置文件由 `linker.cpp` 的 `get_ld_config_file_path(executable_path)`
  选（APEX 里的、`kLdConfigArchFilePath`、VNDK 版本的、默认的），按可执行文件的路径取其中一节。

### 2.6 sigchain（`art/sigchainlib/sigchain.cc`、`sigchain.h`）

它在进程里包住 `sigaction`、`signal`、`sigprocmask`（及 64 位版本），自己向内核登记处理函数，把应用登记的
记在链上；`AddSpecialSignalHandlerFn` 的处理函数先于链上的运行。ART 靠 SIGSEGV 做隐式空检查和栈溢出
检查，所以**进程里任何代码登记信号处理函数都必须经过 x86 一侧的 `sigaction`**，包括 ARM 代码。

## 3. 结构

```
应用进程（一个宿主进程，一个地址空间，machine = GUEST_X86_64）
│
├─ x86-64 模式：shadow 引擎
│    app_process64、ART、framework、dex2oat 编出的应用 Java 代码
│    libvmia_bridge.so ── NativeBridgeItf；JNI、NDK 库的转换；x86 可调用的入口
│        │  ioctl(/dev/vmia-isa, VMIA_ISA_RUN)          ▲ 返回：HVC 门 / 转发的系统调用 / 信号 / 故障
│        ▼                                              │
├─ AArch64 模式：IR JIT（arch/aarch64 → arch/ir → emit_x86_64）
│    ARM linker64、libc、libm、libdl、libc++ …（取自 arm64 镜像，原样）
│    应用的 arm64 .so
│    门库：liblog 之外需要和 x86 一侧共享状态的库的 ARM 外壳（每个函数是一条 hvc）
│    ARM 系统调用（svc）直接进 core，按 AArch64 的表
│
└─ core：同一个 KernelProcess、同一个 GuestMemory、同一张描述符表、同一套信号
```

三处新东西：

| 部分 | 位置 | 性质 |
| --- | --- | --- |
| 设备 `/dev/vmia-isa` | `core/fs/isa_dev.{h,c}`（设备、校验、状态的拷入拷出），线上格式 `core/fs/isa_abi.h` | VMIA 自己的接口，只在 `vmia run --isa aarch64` 时存在 |
| 线程里的第二个执行器 | `worker/linux_x86_64.c`（把 `a64_jit_*` 里与"作为进程的引擎"无关的部分分出来复用，第 5.1 节） | worker |
| guest 组件 | `runtime/guest/bridge/`（第 6–8 节） | 放进 rootfs 的插件，与 `guest/gles`、`guest/vulkan`、`guest/ctl` 同一层 |

core 对 Linux 语义的改动只有第 5.2、5.3 节列的两处（按调用的 ABI 返回和重启；信号投递分成两半）。

## 4. 内核接口：`/dev/vmia-isa`

### 4.1 设备

- 字符设备，misc 主设备号 10，次设备号 241（`/dev/vmia` 是 10:240，`core/fs/vmia_ctl.h`），模式 0666。
  登记方式照 `/dev/vmia`：`core/fs/devfs.c` 里的路径判断、目录项、`open`、`stat` 四处。
- 只有实例以 `--isa aarch64` 启动时才出现在 `/dev` 里（`RunSpec` 的新字段，`core/instance/run_spec.h`；
  设置从命令行来，不读环境）。没有时 `open` 得 `ENOENT`。
- 操作只有 `ioctl`（`KernelFileOps.ioctl_guest`，`core/fd/fd_table.h`）。`read`、`write`、`mmap` 得 `EINVAL`。
- 描述符没有每次打开的可变状态以外的东西：转发位图（4.3 节）记在打开的描述上。实现里宿主 fork 的
  子进程拿到的是位图的**副本**（`KSCOPE_PROCESS`，`tests/core/test_scope.c` 里登记了理由），不是 Linux 那样
  与父进程共用一份：桥在 fork 之前设置一次，之后不改，两者看不出差别；fork 之后再 `SETUP` 的只改自己的。
- 线格式在 `core/fs/isa_abi.h`（只包含 `<stdint.h>`，guest 组件直接包含它），设备在 `core/fs/isa_dev.{h,c}`。

### 4.2 请求

编号按 Linux 的 `_IOC`，类型字节 `0xB7`：

| 请求 | 值 | 方向 | 结构 |
| --- | --- | --- | --- |
| `VMIA_ISA_INFO` | `0x8040B700` | 读 | `struct vmia_isa_info`，64 字节 |
| `VMIA_ISA_SETUP` | `0x4048B701` | 写 | `struct vmia_isa_setup`，72 字节 |
| `VMIA_ISA_RUN` | `0xC340B702` | 读写 | `struct vmia_isa_run`，832 字节 |

别的请求得 `ENOTTY`。

```c
struct vmia_isa_info {          // 全部小端
    uint32_t version;           // 1
    uint32_t isas;              // 位 0：AArch64。别的位为 0
    uint64_t hwcap, hwcap2;     // 给 ARM 一侧 auxv 的 AT_HWCAP、AT_HWCAP2：翻译器执行得了的能力位
    uint32_t page_size;         // 4096：ARM 一侧 AT_PAGESZ
    uint32_t min_signal_stack;  // AT_MINSIGSTKSZ
    uint64_t reserved[4];       // 0
};

struct vmia_isa_setup {
    uint32_t size;              // 72
    uint32_t flags;             // 0
    uint64_t forward[8];        // 位 n 置 1：AArch64 系统调用 n（0..511）不由内核执行，交回调用者（4.4 节）
};

struct vmia_isa_run {
    uint32_t size;              // 832
    uint32_t flags;             // 入：0
    uint32_t exit_reason;       // 出：VMIA_ISA_EXIT_*
    uint32_t exit_info;         // 出：见下表
    uint64_t exit_addr;         // 出：见下表
    uint64_t x[31];             // 入、出：x0..x30
    uint64_t sp, pc;
    uint64_t pstate;            // 只有 NZCV（位 31..28）；其余位必须为 0
    uint64_t tpidr_el0;
    uint32_t fpcr, fpsr;
    uint64_t reserved;          // 0
    uint8_t  v[32][16];         // v0..v31
};
```

`hwcap` 等取自 `guest_cpu_auxv` 对默认的 AArch64 CPU 模型（`guest_cpu_default_baseline(GUEST_AARCH64)`，
worker 的 `isa_start`）给出的值：和 arm64 实例里的进程默认看到的一样。实例的 `--cpu` 说的是 x86-64 的
基线，管不到 ARM 一侧；ARM 一侧的基线现在没有开关。进程不是 x86-64 的（`--isa` 的实例里 `execve` 了一个
arm64 程序）时 `isas` 为 0，`RUN` 得 `ENOTTY`。

### 4.3 `VMIA_ISA_RUN` 的语义

调用线程从 `pc` 开始以给定的寄存器执行 AArch64 代码，直到下表的事件之一。期间线程的 x86-64 状态就是这次
`ioctl` 系统调用停着的状态，和任何一个阻塞的系统调用一样；内核**不在两次调用之间保存任何 ARM 状态**：
返回时全部写回结构，下一次调用全部读入。嵌套（ARM 调回 x86，x86 再调 ARM）因此不需要内核知道：每一层
各有一个结构，在 x86 的栈上。

`ioctl` 的返回值为 0 时 `exit_reason` 有效：

| `exit_reason` | 何时 | `exit_info` | `exit_addr` | 写回的 `pc` |
| --- | --- | --- | --- | --- |
| 1 `HVC` | 执行到 `hvc #imm16` | imm16 | 0 | 这条指令之后 |
| 2 `SYSCALL` | `svc`，x8 在转发位图里 | 0 | x8 的值 | `svc` 之后 |
| 3 `SIGNAL` | 线程有事要回 x86 办：有信号可投递，或线程被踢、进程在冻结或结束（5.3 节）。**可能是虚的**（见下） | 0 | 0 | 被打断处（被打断的系统调用已按 Linux 的规则重启或得 `EINTR`） |
| 4 `FAULT` | ARM 指令的同步故障或陷阱（缺页、未定义指令、`brk`、不对齐的 pc） | 低 16 位信号号，高 16 位 `si_code` | `si_addr` | 出故障的指令（`brk` 也是：pc 留在它上面，要继续的一方自己跳过） |

- `hvc` 在 EL0 是未定义指令，Linux 给 SIGILL。在本设备的 ARM 模式里它被定义成"交回调用者"：只改变了
  原本会崩溃的程序的行为。除此之外 ARM 代码看到的是 arm64 Linux 的用户态。返回 x86 不需要魔法地址：
  桥把 `x30` 指向自己映射的一页 ARM 代码里的一条 `hvc #0`。
- `FAULT` 时内核同时按 Linux 的规则产生同步信号（带 `si_addr`、`si_code`），它和别的信号一样投递到 x86 的
  处理函数；处理函数返回后 `ioctl` 才返回。默认动作是终止的，进程照常终止。
- `SIGNAL` 只表示"回到 x86 再来一次"。实现里循环在片与片之间看到 `interrupted`（被踢）、`exiting`、
  `freezing`、挂着的 seccomp 陷阱或 `kernel_signal_deliverable` 就结束这次 `RUN`，由 `ioctl` 的出口照常
  投递、停止、冻结；这时不知道信号最后有没有处理函数要进（被忽略的、默认动作是停止再继续的也会让调用
  返回）。调用者的规则只有一条：见到 `SIGNAL` 就原样再 `RUN`。被屏蔽的信号不让调用返回。最初写的
  "没有处理函数要进的信号不让调用返回"没有做：那要在 worker 里重复 core 的投递判断。

错误（返回负值，结构不写回）：

| 值 | 何时 |
| --- | --- |
| `EFAULT` | 结构读不了或写不了 |
| `EINVAL` | `size` 不对；`flags`、`reserved` 非 0；`pstate` 有 NZCV 以外的位。`fpcr`/`fpsr` 不校验：`msr` 写得进的值这里都收（翻译器对 FPCR 的哪些位起作用见 90-known-defects.md 的标量浮点一条） |
| `ENOMEM` | 线程的翻译器状态分配不出来 |
| `EBUSY` | 调用来自 ARM 模式（ARM 代码自己 `svc` 调了这个 `ioctl`）；或线程正跑着 vfork 的子进程（子进程结束时线程的寄存器要还给父进程，5.10 节） |
| `ENOTTY` | 未知请求；进程不是 x86-64 的 |

`pc`、`sp` 不校验：指向不可执行或没有映射的地方就是一次 `FAULT`。

### 4.4 ARM 模式里的系统调用

ARM 代码的 `svc #0` 直接进 core，按 AArch64 的表（`linux_aarch64_syscall`，`core/syscall.c`；
x86-64 Linux worker 已经链接着这张表）。入口是 `kernel_isa_syscall`（`core/fs/isa_dev.c`）：它把
`KernelTask.call_machine` 设成 `GUEST_AARCH64`（5.2 节），以**没有寄存器**的 `GuestSyscall`（`regs` 为 NULL）
调这张表，结果由 worker 放进 ARM 的 `x0`。结构的布局、标志的取值（`O_DIRECTORY` 等在两种架构上不同）都由
这张表处理，桥不转换。

要从调用者的寄存器接着做的调用（`clone`、`clone3`、`execve`、`execveat`、`rt_sigreturn`）内核手里没有另一种
指令集的寄存器可给：不在转发位图里时得 `ENOSYS`。别的调用都照常执行，包括 `exit`、`exit_group`（线程、进程
就在 ARM 模式里结束）。

转发位图里的调用不执行，以 `SYSCALL` 交回；桥处理后把结果放进 `x[0]` 再 `RUN`。桥在初始化时设置的集合
和理由：

| AArch64 调用 | 为什么不能直接执行 | 桥怎么做 |
| --- | --- | --- |
| `rt_sigaction` | 处理函数的地址是 ARM 的；登记必须经过 sigchain | 5.3 节。第 1 步：默认和忽略经 x86 的 `signal`；处理函数得 `ENOSYS`，只有 ARM 一侧启动期间的（linker 自己的崩溃处理函数）记下来并报告成功，但不会被调用 |
| `rt_sigprocmask` | sigchain 包着 `sigprocmask`，不让屏蔽它占用的信号 | 调 x86 的 `sigprocmask` |
| `sigaltstack` | 内核里每线程只有一个备用栈，它是 x86 处理函数的帧要去的地方 | 桥自己记 ARM 的备用栈，不动内核的 |
| `rt_sigreturn` | ARM 一侧从来没有内核压的帧 | 当作错误，终止进程 |
| `clone`、`clone3` | 线程必须由 x86 一侧创建 | 5.5 节。第 1 步：`EAGAIN`、`ENOSYS`，写日志 |
| `set_tid_address` | 内核里每线程只有一个地址，x86 的 bionic 在用 | 桥记下 ARM 的，线程结束时代为清零并唤醒 |
| `exit` | 线程结束要让 x86 一侧的线程函数返回 | 5.5 节 |
| `exit_group` | x86 一侧要有机会收尾 | 调 x86 的 `exit` |
| `execve`、`execveat` | 新程序从调用的寄存器起步，那是 ARM 的 | 桥发出同样参数的 x86 `execve` |
| `set_robust_list` | 每线程一个表头 | 返回 `ENOSYS`（5.6 节） |
| `prctl` 里只对 arm64 有意义的（标记指针等） | 另一侧不认 | 返回 `EINVAL` |

seccomp：ARM 模式的调用要让进程的过滤器看到**等价的 x86-64 调用号和 `AUDIT_ARCH_X86_64`**。过滤器是为
x86-64 进程装的，见到别的架构会拒绝；跳过过滤则给了应用一条绕过去的路。需要一张 AArch64 调用号到 x86-64
调用号的表（按名字对应）。安卓 10 只在 SELinux 强制时给应用装过滤器（`Zygote.cpp` 的 `SetUpSeccompFilter`）。
第 0 步没有做这张表：过滤器看到的是 AArch64 的调用号和 `AUDIT_ARCH_AARCH64`（没有绕过，按架构拒绝的过滤器
会拒绝全部 ARM 调用），没有测过。`ptrace` 的系统调用停止在 ARM 模式的调用上不发生（没有寄存器可给追踪者）。

### 4.5 状态机

每个线程两个状态：

```
          VMIA_ISA_RUN
  X86 ─────────────────────▶ ARM
   ▲                          │  hvc / 转发的 svc / 信号 / 故障
   └──────────────────────────┘
```

- 进程里别的线程各自独立；进程的 `machine`、`abi` 始终是 x86-64 的。
- 线程在 ARM 模式里结束（进程被杀、别的线程 `execve`、`exit_group`）：和停在系统调用里的线程一样结束，
  翻译器状态随线程释放。
- fork：ARM 模式里不会发生（`clone` 被转发，不转发时得 `ENOSYS`）；x86 模式里 fork 时没有 ARM 状态要
  复制。实现里宿主 fork 的子进程连同调用线程的翻译器状态一起被复制（写时复制，接着用）；别的线程的在子进程
  里释放（`forget_threads`）。
- `execve`：设备的描述符按 `O_CLOEXEC` 关闭与否照常；新程序没有 ARM 状态（`isa_exec` 释放调用线程的
  翻译器状态，地址空间的那份清空）。

## 5. 一个进程、一个线程里两种指令集：逐项

### 5.1 现在的假设，和要改的

读到的现状：

- 一个 worker 进程只有一个引擎：`worker.engine`，由 `start_engine` 按 `process.machine` 在 shadow 引擎和
  `linux_aarch64_ir_jit_engine` 之间选一个（`worker/linux_x86_64.c`）。
- `abi/guest_abi.h` 写明"a worker runs guests of one architecture only"：`GuestContext` 是按架构编译的类型，
  x86-64 worker 里它是 x86-64 的，AArch64 的寄存器经不透明缓冲区传递（`CROSS_AARCH64_CONTEXT_WORDS`，
  `worker/cross_aarch64_elf.h`）。
- `a64_jit_init` 给 SIGSEGV、SIGBUS、SIGILL、SIGFPE、SIGTRAP 装自己的宿主信号处理函数；`a64_jit_open` 用
  `exec_hooks_set` 占用地址空间唯一的执行后端位置（`core/task/exec_hooks.h`：一个 `GuestMemory` 一个后端）。
  shadow 引擎对两者都有自己的（`engine/shadow/x86_64.c` 的 `exec_hooks_set`）。
- 引擎的 `resume` 不返回；系统调用由引擎以 C 调用交给 `handle_syscall`，返回后引擎从 `call->regs` 继续
  （`host/linux/engine.h`，`LinuxSyscallHandler`）。
- 实例共享的翻译池在 `a64_jit_init` 里由实例的第一个进程建立，靠 fork 继承（`MAP_SHARED` 匿名映射）。

要改的（都在 worker，不动 IR 和前端）。第 0 步做成的样子写在每条后面的"实现"里：

1. 把 `a64_jit_*` 分成两层：**执行器**（每线程的 `CrossAArch64Thread`、私有翻译区、共享池、
   `cross_aarch64_thread_run_slice` 的循环）和**引擎外壳**（宿主信号处理函数、`resume`、`start`、`clone`）。
   arm64 实例照旧用外壳；x86-64 进程里的 ARM 模式只用执行器。
   实现：都还在 `worker/linux_x86_64.c` 里，没有分出新文件或 `sources.txt` 的新段（执行器要的东西
   `linux-x86_64-worker` 已经全链接着）。执行器是 `a64_exec_init`（共享池和计数，原 `a64_jit_init` 的后一半）、
   `a64_exec_space_new/free`（地址空间的那份，`A64JitSpace`）、`a64_jit_alloc_thread`（现在带 CPU 模型的参数：
   x86-64 实例的 `worker.cpu` 是 x86 的）和 `cross_aarch64_thread_run_slice`；外壳是 `a64_jit_init` 剩下的宿主
   信号处理函数、`a64_jit_open` 的 `exec_hooks_set` 和库的提示窗口、`start`/`clone`/`fork`/`resume`。ARM 模式
   是 `isa_start`（实例）、`isa_open/close/exec`（进程）、`isa_thread_free`（线程）、`isa_run`（循环）。执行器
   不靠宿主信号取 guest 的故障（内存访问经 `GuestMemory` 检查），所以不需要自己的宿主信号处理函数；shadow
   引擎的照旧。`cross_aarch64_elf.{h,c}` 加了 `cross_aarch64_thread_isa_load/save`（线格式与线程状态互转）、
   `cross_aarch64_thread_syscall_result`、`cross_aarch64_thread_hvc`。
2. 执行后端的钩子做成转发：`invalidate`、`shared_view`、`code_sync` 同时告诉 shadow 引擎和执行器（后者只是
   `map_gen` 加一，`a64_jit_invalidate`）。只在进程第一次 `RUN` 之后才接上。
   实现：转发放在 core，不在 worker：`GuestMemory` 多一个**第二听者**的位置（`exec_also`，
   `exec_hooks_also`，`core/task/exec_hooks.h`），`exec_invalidate`、`exec_shared_view`、`exec_code_sync` 先告诉
   后端、再告诉它。后端（shadow 引擎）仍是唯一的：往 guest 内存的写（`copy_out`）和宿主阻塞只归它，它在
   `execve`、fork 时重新 `exec_hooks_set` 也不会把第二听者挤掉。两个登记不竞争。接上的时机不是"第一次 `RUN`
   之后"，而是 `--isa` 实例里每个 x86-64 进程一开始（`isa_open`，那时只有一个线程；钩子的登记没有锁，多线程
   之后不能改）：这样执行器第一次跑时对地址空间的了解是完整的（哪些映射是共享的、哪些范围失效过），代价是
   `--isa` 实例里每次 `mmap`/`munmap`/`mprotect` 多一次 `cross_aarch64_space_invalidate`（没有量）。在同一个
   宿主进程里 fork 出来的 guest 进程（`--debug window`）拿一份新的，并当作"共享映射未知"。
3. 共享池在 `--isa aarch64` 的实例启动时就保留地址（现在是 3 GiB 元数据加 3 GiB 代码，`MAP_NORESERVE`），
   这样 zygote fork 出来的应用进程都继承它，同一个应用的各进程、下一次启动都用得上已有的翻译
   （30-persistent-translations.md）。
   实现：`isa_start` 在实例的第一个进程里、zygote 和任何 fork 之前调 `a64_exec_init` 和
   `a64_jit_share_take`。池和 arm64 实例的是同一个，键也一样（代码所在文件的身份和内容）；实例结束时保存的
   文件也是同一种（`LINUX_BROKER_CACHE_AARCH64_GUESTS`，x86-64 guest 的翻译是另一个文件，两者并存）。
   检查 L 的 `isa-call-cache-warm`：第二次运行从文件取到第一次的翻译（41 块取 41 块；匿名内存里现写的代码
   每次重译，和 arm64 实例一样）。库的提示窗口（`lib_hint_low/high`）没有接：ARM 库落在 mm 给的任何地址，
   位置无关的块仍按内容复用。
4. ARM 模式的循环跑在哪里：设备的 `ioctl` 在 core 里只做校验并把结构读进线程的待办缓冲，返回一个内部
   结果；`handle_syscall` 在这次调用的锁放掉之后（`kernel_thread_syscall_end` 之后）看到待办，就在分派栈上
   跑执行器的循环，结束时写回结构、设 `rax`，再回到 shadow 引擎。不在持锁的系统调用里面跑 guest 代码。
   循环的样子就是 `a64_jit_resume` 去掉"不返回"：每片之间看 `interrupted`、`exiting`、`freezing`、
   `kernel_signal_deliverable`。
   实现（`handle_syscall` → `isa_run`）与上面有两处不同。其一，**线格式的状态由 core 拿着**：`RUN` 的
   `ioctl` 校验后把结构读进 `KernelTask.isa`（`KernelIsaThread`，每线程一份，第一次 `RUN` 时分配，随任务
   释放）并标上"待办"；worker 看到待办（`kernel_isa_pending`），放掉这次 `ioctl` 的锁，`kernel_isa_begin`，
   跑循环（每片拿 `KSYS_LOCK_MM_READ`），结束时把状态导回那份结构、`kernel_isa_exit`，再拿锁、
   `kernel_isa_end` 写回调用者的内存，**然后才**用 `kernel_thread_syscall_end` 结束这次 `ioctl`（结果 0 或
   `EFAULT`/`ENOMEM`）。也就是说 ARM 代码是在 `ioctl` 结束**之前**、不持锁地跑的，不是之后：这样信号的帧、
   冻结、线程的结束都发生在 `ioctl` 的出口，和任何阻塞过的系统调用一样，不用给 core 加第二种出口。其二，
   内核因此在一次 `RUN` **期间**有一份 ARM 状态（两次调用之间没有，4.3 节的话仍然成立）。

被否决的做法：

- **让 shadow 引擎和 IR JIT 互相以 C 调用嵌套**（ARM 调回 x86 时在执行器里面再进 shadow 引擎）。shadow 引擎
  的 `resume` 不返回，guest 代码直接跑在宿主寄存器上，没有"跑到某处再回来"的入口；嵌套深度也会压在分派
  栈上。无状态的 `RUN` 把嵌套放在 guest 的 x86 栈上，内核里永远只有一层。
- **内核里保存每线程的 ARM 上下文栈**。那样快照、fork、信号都要认识它；现在这些都只看到 guest 内存。
- **把应用进程整个当 AArch64 进程，系统库经反方向的桥调回 x86**。ART 和 framework 才是进程的主人，
  方向反了。

### 5.2 系统调用的 ABI 跟着调用走

core 里有 60 处经 `process->abi` 取 ABI（`core/task/sys_signal.c` 17 处、`ptrace.c` 14 处、`syscall_compat.c`
11 处、`snapshot.c` 7 处，其余零散）。AArch32 进 AArch64 进程时的做法是在 `execve` 时把整个进程的 `abi` 换掉
（`cross_aarch64_program_abi`）；IA-32 与 x86-64 共用一种 `GuestContext`。这里两者都不成立：进程的 ABI 是
x86-64 的，个别调用是 AArch64 的，寄存器类型也不同。

做法：系统调用的结果写回、重启时回退 pc 和调用号、`ptrace` 的系统调用停止、seccomp 的回滚这几处，改用
"这次调用的 ABI"（由 `GuestSyscall.abi` 得到；为 0 时是 `process->abi`，现有行为不变）。写回的是 ARM 的
`x0`，回退的是 ARM 的 pc。信号帧、快照、`ptrace` 的寄存器视图仍用 `process->abi`（见下）。
`core/task/guest_thread.c` 的 `kernel_thread_syscall_end` 里 `task->process->abi->syscall_return` 是第一处。

**第 0 步实际做的**比这窄，也不在同样的位置：

- 逐处读了之后，经 `process->abi` 的那些处几乎都是"对寄存器做事"（写回结果、回退、压帧、`ptrace` 读写）。
  ARM 模式的调用不给 core 寄存器（`GuestSyscall.regs` 为 NULL，表里本来就处处判它），这些处就都不碰：
  结果由 worker 写进 ARM 的 `x0`（`cross_aarch64_thread_syscall_result`），调用用
  `kernel_thread_syscall_end_bare` 结束（只放锁、处理线程和进程的结束，不投递、不写回，线程的出口工作位
  留给 `ioctl` 的出口）。所以 `process->abi` 的 60 处一处也没改。
- 真正跟着调用走的是**按机器取布局和取值**的几处，它们读的是 `process->machine` 或文件表的 `machine`：
  `struct stat` 的布局（`core/fd/sys_file.c` 的 `put_stat`）、`openat2` 的标志取值、消息队列 `mq_open` 的
  标志（`core/ipc/mqueue.c`）、System V IPC 的结构（`core/ipc/sysvipc.c`）。新加 `KernelTask.call_machine`
  和 `kernel_call_machine(task, own)`（`core/task/task.h`）：为 0 时是进程自己的，现有行为不变；
  `kernel_isa_syscall` 在调用期间设成 `GUEST_AARCH64`。分派器本来就按表把机器显式传给的那些
  （`fcntl`、`epoll`、`uname`、`clone`）不用改。`isa_call.c` 的 `fstat` 一项验的就是这个。
- 被打断的调用的重启：ARM 的规则（`GuestAbi.restart_kind`，AArch64 的）由 `kernel_isa_syscall` 取，见 5.3 节。
- 仍按进程走、没有改的：`/proc/cpuinfo` 和 sysfs 的 CPU 信息（5.8 节要的是路径转发）、FUSE 的标志换算、
  `ptrace` 的系统调用停止和寄存器视图、seccomp 看到的架构（4.4 节）、`clone` 的 TLS 参数位置（`clone` 不在
  ARM 模式里执行）。

### 5.3 信号

原则：**内核只向 x86 的处理函数投递，帧只压在 x86 的栈上**。ARM 的处理函数由桥在 x86 的处理函数里用
`RUN` 调用。这样没有跨指令集的信号帧，sigchain 的不变量也保住了。

- **登记**。ARM 的 `rt_sigaction` 被转发。桥为这个信号向 x86 的 `sigaction`（进程里解析到的那个，即
  sigchain 的包装）登记一个自己的 x86 处理函数，把 ARM 的处理函数、标志、掩码记在自己的表里；查询旧动作时
  从表里答。`SIG_DFL`、`SIG_IGN` 原样传下去。
- **x86 模式下来信号**。照常。若处理函数是桥的，它在线程的 ARM 栈上（或桥记的 ARM 备用栈上，
  `SA_ONSTACK`）用 `RUN` 调 ARM 的处理函数，参数是信号号、`siginfo`（两种架构上布局相同，要核对）和一份
  合成的 ARM `ucontext`。
- **ARM 模式下来信号**。循环在片与片之间发现有信号可投递，就结束这次 `RUN`：先把被打断的 ARM 系统调用
  按 Linux 的规则处理（进处理函数且没有 `SA_RESTART` 的得 `EINTR`，否则回退重启），把 ARM 状态写回结构，
  `exit_reason = SIGNAL`，`ioctl` 的返回值设为 0；然后在 x86 的寄存器上压帧、进处理函数。处理函数返回
  （x86 的 `rt_sigreturn`）后，桥看到 `SIGNAL`，原样再 `RUN`。
  - 这要求 core 的投递分成两半：**被打断的上下文**（ARM 的 ABI 和寄存器：决定重启还是 `EINTR`）和**帧所在
    的上下文**（x86 的）。现在 `kernel_thread_safe_point`、`kernel_thread_syscall_end` 假定两者是同一个。
    这是 core 里第二处、也是最后一处语义上的改动。
  - 第 0 步的实现没有把投递分成两半，只加了一个钩子。ARM 的调用被打断（表返回 `EINTR` 或
    `ERESTARTNOINTR`，且按 AArch64 的规则这个调用可以重启）时，`kernel_isa_syscall` 记下重启的种类和原来的
    `x0`，让这次 `RUN` 立刻以 `SIGNAL` 结束；`kernel_isa_exit` 把结构写成**重启的样子**（pc 退回 `svc`，
    `x0` 是原来的第一个参数）。随后 `ioctl` 的出口照常投递；`enter_handler`（`core/task/sys_signal.c`）进
    第一个处理函数时调 `kernel_isa_handler`：这个处理函数不让它重启（没有 `SA_RESTART`，或这类调用见到任何
    处理函数都不重启）就把结构改成 **`EINTR` 的样子**（pc 回到 `svc` 之后，`x0 = -EINTR`），直接改调用者内存
    里的那两个字。没有处理函数进（被忽略、停止后继续）就保持重启的样子。桥再 `RUN` 时两种情形都自然接上。
    `isa_call.c` 的 `test_signal` 验了三种：自旋中被打断、阻塞的 `read` 得 `EINTR`、`SA_RESTART` 下重启后
    读到处理函数写的字节；处理函数里再跑 ARM 代码（嵌套的 `RUN`）也在其中。
  - 桥的处理函数要给 ARM 处理函数一份 ARM 的 `ucontext`：被打断的 ARM 状态就在最内层那次 `RUN` 的结构
    里，桥在线程块里记着它的地址。ARM 处理函数改了 `ucontext` 的，写回结构。
- **ARM 代码的同步故障**。`FAULT`：信号带着 `si_addr` 投递到 x86。ART 的故障处理函数先看
  （它发现 pc 不在自己的代码里，交给下一个）；桥经 `getSignalHandler(SIGSEGV)` 挂在 sigchain 上的处理函数
  接着看：线程的最内层 `RUN` 结构标着 `FAULT` 时，这是 ARM 代码的故障，有 ARM 处理函数就调它，没有就
  交给链上的下一个（最后是 debuggerd）。
- **桥自己的 x86 代码被信号打断**时也可能要跑 ARM 处理函数：桥在动 ARM 栈之前先把新的栈底记进线程块
  （一次存储），处理函数只用它以下的空间。
- **进程级信号**选中一个正在 ARM 模式的线程：踢它（`LinuxEngine.kick` 置 `interrupted`），循环在下一片
  之前出来，同上。

被否决的做法：在 ARM 栈上压 arm64 的 `rt_sigframe`、直接进 ARM 处理函数（arm64 实例现在的做法）。那样
ARM 处理函数绕过 sigchain；x86 处理函数遇到 ARM 模式下的信号时又要反过来压 x86 帧，一个线程里两种帧
交错，`sigreturn` 要知道回哪种模式。

### 5.4 TLS

x86 的 FS 基址和 ARM 的 `TPIDR_EL0` 互不相干：前者是停着的 x86 状态的一部分，后者在 `RUN` 的结构里进出。
ARM 的 `__set_tls` 是 `msr tpidr_el0`，不是系统调用，值随下一次返回写回结构；桥在线程块（x86 的 TLS）里
记着本线程 ARM 一侧的 `tpidr_el0` 和 ARM 栈顶，每次进入时填上。

### 5.5 线程

要求：进程里每个内核线程都是 x86 的 bionic 建的（ART 要挂接、枚举、挂起它们）；而任何跑 ARM 代码的线程
都要有 ARM bionic 的线程状态（`pthread_internal_t`、TLS、`errno`）。原装的 ARM bionic 没有"收养一个现成
线程"的公开入口，它的内部布局也不该由桥去伪造。

做法：**ARM 一侧的线程状态只由 ARM 的 `pthread_create` 自己建立，桥只在 `clone` 这一层接手。**

- **ARM 代码建线程**。ARM 的 `pthread_create` 分配好栈和 TLS 后发出 `clone`，被转发。桥调 x86 的
  `pthread_create` 建一个分离的线程，把这次 `clone` 的寄存器快照交给它；新线程取自己的 tid 报回来，
  然后以"`x0 = 0`、`sp = child_stack`、`tpidr_el0 = tls`、pc 在 `svc` 之后"`RUN`。发起的线程收到 tid 后
  按 `CLONE_PARENT_SETTID` 写 `*ptid`，把 tid 作为 `clone` 的结果放进 `x0`。
- **线程结束**。ARM 的 `pthread_exit` 最后发 `exit`，被转发：桥按 ARM 登记的 `set_tid_address`
  （或 `clone` 的 `CLONE_CHILD_CLEARTID`）把那个字清零并 `FUTEX_WAKE`，然后让 x86 的线程函数返回，
  x86 的 bionic 照常结束线程。分离的线程在这之前已经解除了自己 ARM 栈的映射，此后不再有 ARM 代码运行。
- **x86 建的线程第一次进 ARM**（Java 线程调原生方法、音频回调线程）。桥在某个已有 ARM 状态的上下文里调
  ARM 的 `pthread_create`，线程函数是桥的一小段 ARM 代码；它发出的 `clone` 这次不建内核线程，而是把准备好
  的栈和 TLS 交给当前线程收下。当前线程先 `RUN` 进那个线程函数，它立刻 `hvc` 回来并停在那里；此后本线程
  的每次 ARM 调用都跑在这个 ARM 栈上。x86 线程结束时（`pthread_key` 的析构函数）桥让那个线程函数返回，
  ARM 的 `pthread_exit` 照常收尾。
- **主线程**是 ARM linker 启动时自己建立的（2.5 节）。

`gettid`、`getpid` 在两侧是同一个内核线程的，结果一致。

### 5.6 futex 与 robust list

futex 按地址，两种模式用同一个内核实现，互相可以唤醒（5.5 节靠这一点）。robust list 每线程一个表头，
x86 的 bionic 可能在用；ARM 的 `set_robust_list` 被转发并拒绝。bionic 是否用 robust list 没有核对。

### 5.7 ptrace、core dump、调试

线程在 ARM 模式时，tracer 和 core dump 看到的是 x86 的寄存器：停在一次 `ioctl` 系统调用里。ARM 的寄存器
在 JIT 里，不提供 ARM 的 ptrace 视图。后果：debuggerd 的墓碑里 ARM 代码崩溃的线程只有桥的栈帧。补救在
guest 一侧：桥的故障处理函数在交给链上下一个之前，把 `RUN` 结构里的 ARM 寄存器和 ARM 库的映射写进
logcat。VMIA 的 GDB 服务（40-vdebug.md）不认 ARM 模式。

### 5.8 ARM linker 看到的进程：路径、maps、auxv

- **路径。** ARM 的库放在 `/system/lib64/arm64/`（AOSP 自己为桥的 `cpuinfo` 用的就是
  `/system/lib64/<isa>/` 这个位置，2.1 节）。ARM linker 按镜像的 `ld.config` 会去 `/system/lib64` 找库，找到的是
  x86 的，所以要一份自己的配置。**不需要重定向任何路径**：
  - linker 找配置时先看以自己的指令集命名的文件（`bionic/linker/linker.cpp` 的 `kLdConfigArchFilePath`，
    `/system/etc/ld.config.arm64.txt`），再看 `ld.config.<vndk>.txt`。放一个文件即可
    （`guest/bridge/etc/ld.config.arm64.txt`）；x86 的 linker 找的是 `ld.config.x86_64.txt`，不受影响。
  - `/proc/self/exe` 只在 linker 是被 `PT_INTERP` 带起来时才读。桥用 linker 的另一种用法
    `linker64 程序`（`linker_main.cpp` 的 `exe_to_load`）起它，程序的路径来自 `argv[1]`。
  - 配置里的 `default` 命名空间对外可见（`libnativeloader` 要拿它作父空间），找 `/system/lib64/arm64`；
    `runtime` 命名空间只给 `libicuuc`、`libicui18n`（`libnativeloader` 把应用的空间单独链到它），目录是
    `/system/lib64/arm64/runtime`。
  - 被否决：在桥里按一张重定向表改 `openat`、`readlinkat` 等的路径（原来的设计，不需要）；在内核里按线程
    模式改写路径（一个进程两种文件系统视图，是 Linux 没有的语义）；把 ARM 的库直接放进 `/system/lib64`（同名）。
- **`/proc/self/maps`** 是同一个地址空间的，ARM 代码看到 x86 的库，反过来也是。ARM 的
  `dl_iterate_phdr` 只列 ARM linker 装的库，x86 的只列 x86 的：各自的展开器只认识自己的库，这正是需要的。
- **auxv**：ARM linker 的由桥在假的初始栈上给出（6.2 节）。`/proc/self/auxv` 仍是进程的（x86 的），bionic
  用的是传给它的那份。
- **`/proc/cpuinfo`**：AOSP 在应用进程里把 `/system/lib64/arm64/cpuinfo` 绑定挂载上去（2.1 节），镜像里
  放一份 arm64 的文本即可。这要求 VMIA 的挂载命名空间支持把一个文件绑定到 procfs 的文件上：**现在不支持**，
  挂载得 `ENOTDIR`，应用看到 x86 的那份（第 16 节）。

### 5.9 地址空间

一个地址空间、一种页大小（4 KiB；`cross_aarch64_guest_abi_4k`），上限是 x86-64 的 2^47。ARM 库由 ARM linker
在 ARM 模式里 `mmap`，走同一个 mm。AArch64 代码对 47 位地址没有要求。arm64 实例里 `a64_jit_open` 给库的
映射设了一个提示窗口（`lib_hint_low/high`），与共享翻译能否在不同地址复用有关；x86-64 进程里是否也要让
ARM 模式的文件映射落进这个窗口，第 0 步核实。核实的结果：不需要。`isa_call.c` 把 ARM 代码从文件映射到
mm 给的地址，第二次运行照样从保存的文件取到翻译；窗口没有接。

shadow 引擎对可执行的文件映射有自己的登记（`LinuxEngine.mapped_file`）。ARM 库映射成可执行时它也会被
告知；它会不会因此做多余的工作，第 0 步核实。结果：没有看到错误（测试通过），多余的工作没有量。

### 5.10 fork、vfork、exec

- ARM 代码 `fork`：`clone` 被转发，桥调 x86 的 `fork`，子进程里以 `x0 = 0` 继续。两侧的 `atfork` 处理函数
  各自运行（ARM 的由 ARM 的 `fork` 包装在 `svc` 前后调）。
- ARM 代码 `vfork`、`posix_spawn`（`CLONE_VM | CLONE_VFORK`）：第一版当作 `fork`。真的共享内存时，子进程会
  从桥的处理函数返回并继续使用父线程的 x86 栈，父线程回来时栈帧已被改写。
- `execve` 被转发（4.4 节）。应用 `exec` 自己带的 arm64 可执行文件是另一回事：新进程整个是 AArch64 的
  （`detect_and_configure_guest_arch` 已经这样处理 AArch64 的 ELF），但它的 `PT_INTERP` 是
  `/system/bin/linker64`，镜像里那是 x86-64 的。用 Linux 自己的机制解决：`binfmt_misc`
  （`core/fs/binfmt_misc.h`）登记一条按 ELF 头匹配 AArch64 的规则，解释器是 ARM 的 linker
  （它支持 `linker64 程序 参数...` 的用法，`linker_main.cpp` 的 `exe_to_load`）。放在第 3 步。

### 5.11 快照

第一步拒绝，写法照 IA-32 和 AArch32（`core/snapshot/snapshot.c`）：实例里有进程打开着 `/dev/vmia-isa` 时，

```
no snapshot: a process has the ISA bridge open, which a snapshot does not save yet
```

`vmia snapshot` 退出 1，进程继续（做了：`core/snapshot/snapshot.c` 的 `put_file`；检查 L 的
`isa-call-held` 在线程正处于 ARM 模式时要快照，验这一行）。`vmia restore` 不接受 `--isa`：恢复出来的实例
没有设备。以后可以做：内核不保存 ARM 状态，冻结时让 ARM 模式的线程以一个新的
退出原因回到 x86（状态都在 guest 内存里），快照就只含 x86 状态；恢复后桥重新 `RUN`。设备的描述符要能按
"提供的"重建。

## 6. guest 组件之一：桥库与 ARM 一侧的启动

### 6.1 文件

`runtime/guest/bridge/`，全部由 zig 构建，不链接任何 libc 的静态部分，做法照 `tools/build_guest_gles.sh`
（`-nostdlib -shared -fPIC`）：

| 产物 | 架构 | 装在 | 内容 |
| --- | --- | --- | --- |
| `libvmia_bridge.so` | x86-64 | `/system/lib64/` | `NativeBridgeItf`（`bridge.c`）；设备和转发的调用（`arm.c`）；ELF 装载，只用于 ARM linker（`load.c`）；入口池（`entry.c`）；JNI 的转换（`jni.c`）；以后还有信号、线程、NDK |
| `vmia_bridge_arm` | arm64 | `/system/lib64/arm64/` | ARM 的宿主程序（PIE，`arm_host.c`）：`main` 把 ARM 一侧的函数表（`bridge_wire.h`）交给桥然后停住；JNI 两张函数表的 `hvc` 桩；返回用的 `hvc #0`；以后还有 ARM 线程函数 |
| 门库 `libandroid.so`、`libEGL.so` … | arm64 | `/system/lib64/arm64/` | 第 7 节 |
| `ld.config.arm64.txt`、`cpuinfo` | 文本 | `/system/etc/`、`/system/lib64/arm64/` | 5.8 节 |

桥按自己所在的目录（`dladdr`）找 `arm64/`，不写死 `/system`。

桥库要用 x86 bionic 的少数函数（名单是 `guest/bridge/api/libc.txt`：`pthread_getspecific`、`signal`、
`sigprocmask`、`malloc`、`exit`、`dlopen` 等；只用结构布局在各个 C 库里都相同的，所以同一个库在 musl 的程序里
也能装，检查 L 就是这样跑的）。zig 没有 bionic 的 sysroot：构建时现做一个只有符号名的
`libc.so`/`libdl.so` 外壳来链接，产物里只留下 `DT_NEEDED` 和未定义符号，装入时由镜像的 linker 解析。
ARM 的宿主程序对 ARM 的 `libc.so`、`libdl.so` 同样处理。

### 6.2 起 ARM linker，还是自己写装载器

**用原装的 ARM linker。** 理由：

- 应用的库依赖它的全部行为：命名空间（`NativeBridgeCallbacks` 的命名空间回调就是它的函数的对应物）、
  `DT_RUNPATH`、Android 的压缩重定位、ELF TLS、`dl_iterate_phdr`、`dlopen` 的调用者判断、应用自己在 ARM
  代码里调的 `dlopen`。自己写等于重写 linker。
- ARM 的 libc 与 linker 是一对（`libdl.so` 的实现在 linker 里，主线程的 TCB 由 linker 建）。

启动（`initialize` 里，应用进程的主线程上）：

1. 桥用 x86 的 `mmap` 把 ARM 的 `linker64` 的 `PT_LOAD` 段映射进来（文件映射，权限照段）。这是桥里唯一的
   ELF 装载代码，只处理这一个不需要重定位处理的对象（linker 自重定位）；宿主程序由 linker 自己映射、重定位。
   宿主程序没有 `PT_INTERP`（静态 PIE，检查 L 的替身）时，直接映射并运行它，没有 linker。
2. 另映射一块 ARM 主线程栈，在栈顶摆好 Linux 的初始栈：`argc`、`argv`（`linker64`、`vmia_bridge_arm`
   的路径）、`envp`（进程此刻环境的一份拷贝，去掉 `LD_` 开头的：它们说的是 x86 的库）、auxv：`AT_PHDR`/
   `AT_PHNUM`/`AT_PHENT`/`AT_ENTRY`（**linker 自己的**：`AT_ENTRY` 是它的入口，它由此知道自己是被直接运行的）、
   `AT_BASE` 为 0、`AT_PAGESZ`、`AT_HWCAP`/`AT_HWCAP2`/`AT_MINSIGSTKSZ`（`VMIA_ISA_INFO` 给的）、
   `AT_RANDOM`、`AT_SECURE = 0`、`AT_UID` 等、`AT_PLATFORM = "aarch64"`；没有 `AT_SYSINFO_EHDR`（ARM 一侧
   暂时没有 vDSO，bionic 退回系统调用）。
3. `RUN`：`pc` 是 linker 的入口，`sp` 是初始栈。linker 自重定位、读配置、装入 libc 等、跑构造函数，最后
   跳到宿主程序的入口，libc 调它的 `main`。期间 `set_tid_address`、linker 的崩溃处理函数的 `rt_sigaction` 等以
   `SYSCALL` 交回（4.4 节）。
4. `main` 执行 `hvc #1`，`x0` 指向一张表（`struct bridge_host`，带版本号）：ARM 的 `dlopen`、`dlsym`、`dlclose`、`dlerror`、`android_dlopen_ext`、
   `android_create_namespace`、`android_link_namespaces`、`android_init_anonymous_namespace`、
   `android_get_exported_namespace`（后四个在 `libdl_android.so` 里）、JNI 桩的地址和返回用的 `hvc #0` 的地址
   （第 2 步加 `pthread_create`、`malloc`、`free`）。桥记下
   它们；`main` 就此停住，主线程的 ARM 栈从这里往下用。
5. linker 出错会 `exit_group`（2.5 节的 `_exit`）：被转发，桥把它变成 `initialize` 返回 `false`。

被否决的做法：**由内核装载**（给设备加一个"装入程序"的请求，复用 `linux_program_install`）。它现在的前提
是地址空间里没有 guest 映射（`host/linux/program.h`），要另做一个不清空的变体；而用户态装载是 Linux 上
本来的分工，设备保持成"一个 CPU"。

### 6.3 两个 libc 同处一个进程

| 项 | 处理 |
| --- | --- |
| `malloc` | 各用各的堆。规则：谁分配谁释放。接口上所有权跨界的地方逐个处理：已知的一处是 `NativeActivity` 的 `onSaveInstanceState`（应用用 `malloc` 返回缓冲，framework 用 `free` 释放，`android_app_NativeActivity.cpp`）：入口把内容拷进 x86 `malloc` 的缓冲，再用 ARM 的 `free` 释放原来的 |
| `errno` | 各自的 TLS，互不传递。门库的函数若承诺设置 `errno`，门在返回前把 x86 的值写进 ARM 的 |
| stdio | 各自缓冲，同一个描述符，输出可能交错 |
| `atexit`、析构 | 桥登记一个 x86 的 `atexit` 函数（`__cxa_atexit`），按后登记先运行的次序跑到它时，让 ARM 主线程的 `main` 返回，ARM 的 libc 跑自己的 `atexit` 和析构，它最后的 `exit_group` 被转发后回到这个函数。反过来 ARM 代码调 `exit` 时，ARM 的先跑，`exit_group` 被转发，桥再调 x86 的 `exit`。只在 ARM 的主线程上这样做；别的线程调 `exit` 时 ARM 的析构不跑。应用通常被直接杀掉，这条路少走 |
| locale | 各自的 |
| `environ` | ARM 一侧是启动时的拷贝，之后两侧各改各的 |
| 系统属性 | ARM 的 bionic 自己映射 `/dev/__properties__`，直接可用 |
| 信号 | 5.3 节 |
| `dl_iterate_phdr`、展开 | 各自只看到自己的库。ARM 的展开器走到返回用的 `hvc #0` 那一帧就没有展开信息了，停在那里。**C++ 异常不跨界**：JNI 本来就不允许；ARM 里没接住的异常走到边界即 `std::terminate` |
| `abort` | ARM 的 `abort` 用 `tgkill` 给自己发 SIGABRT，直接执行，信号照 5.3 节到 x86，debuggerd 处理 |

## 7. guest 组件之二：库的分类与门

### 7.1 分类

NDK 给应用的系统库的清单读自 `system/core/rootdir/etc/public.libraries.android.txt`（Android 10）。原则：
**只和内核打交道的库用 arm64 镜像里原装的，翻译执行；要和进程里 x86 一侧共享状态的库做成门。**

| 库 | 做法 | 说明 |
| --- | --- | --- |
| `libc`、`libm`、`libdl`、`libstdc++`、`libc++`（系统的） | 原装 | 任务给定 |
| `libz`、`liblog`、`libsync` | 原装 | 自成一体；`liblog` 自己写 logd 的套接字。第 1 步核实（ReDroid 10 镜像里各库的 `DT_NEEDED`）：它们只依赖彼此和 `libc`、`libm`、`libdl`、`libc++`，不要 `libcutils`。另带 `libdl_android.so`（命名空间的函数）和 `libnetd_client.so`（`libc` 自己 `dlopen` 它） |
| `libicuuc`、`libicui18n` | 原装 | 数据文件与 x86 的共用 |
| `libandroid`、`libnativewindow`、`libjnigraphics` | 门 | 句柄是 x86 对象的指针（`ANativeWindow*`、`AAssetManager*`、`ALooper*`），在 ARM 一侧不解引用 |
| `libEGL`、`libGLESv1_CM`、`libGLESv2`、`libGLESv3` | 门 | 7.5 节 |
| `libvulkan` | 门，第 3 步 | 有回调和大量结构；两种架构上结构布局相同（都是 LP64、8 字节对齐），指针原样传 |
| `libOpenSLES`、`libaaudio`、`libOpenMAXAL`、`libamidi` | 门，第 2–3 步 | 回调从 x86 的音频线程进 ARM：7.2 节的反向入口，5.5 节的线程收养 |
| `libmediandk`、`libcamera2ndk`、`libbinder_ndk`、`libneuralnetworks` | 门，第 3 步 | 回调多 |
| `libRS`、`libwebviewchromium_plat_support` | 不做 | 用到再说 |

被否决：把 arm64 镜像里整套 framework 原生库都搬来翻译。进程里会有两份 Binder 状态、两份图形栈，而且
最重的代码又回到翻译上。

### 7.2 门的机制

- **ARM → x86。** 门库里每个导出函数是两条指令：`hvc #n; ret`。`RUN` 以 `HVC` 返回，桥按 `n` 查描述表：
  目标的名字（首次用 x86 的 `dlsym` 解析并缓存）和签名串。桥按签名把 AAPCS64 的参数（x0–x7、v0–v7、栈）
  搬成 SysV 的（rdi…r9、xmm0–7、栈），调用，把返回值放回 `x0`/`v0`，再 `RUN`。指针原样传：同一个地址
  空间，两种架构的基本类型大小和对齐相同。`n` 只有 16 位：门库各占一段编号，JNI 的表占一段。
- **x86 → ARM**（原生方法的入口、回调）。桥给出一个 x86 可调用的地址，它带着（ARM 函数地址，签名）。
  入口不在运行时生成代码：桥库里有一页预先写好的相同的小桩，每个桩取自己旁边数据页里的一项然后跳到公共
  的搬运代码；入口不够时把这一页从桥库的文件再映射一份（只读可执行），配一页新的匿名数据。这样没有
  可写又可执行的内存，shadow 引擎对这页代码的翻译也按文件共享。同一个（ARM 函数，签名）只有一个入口，
  入口不释放：运行时可能还留着它（被取消登记的方法正在另一个线程里跑），而入口的数目受代码的数目限制。
- 签名串的字母：整数和指针、32 位整数、`float`、`double`、无返回值、"x86 函数指针要换成 ARM 的入口"
  （回调参数）、"变参，按格式另行处理"。结构按值传递和 `long double`（x86 是 80 位，arm64 是 128 位）
  不支持，生成器遇到就报错，逐个手写。

### 7.3 JNI

- **原生方法入口**（x86 → ARM）：`getTrampoline(handle, name, shorty, len)` 用 ARM 的 `dlsym` 找到函数，
  按 shorty（`Z B C S I J F D L V`）造一个入口。入口把第一个参数换成本线程的 ARM `JNIEnv*`，其余按
  shorty 搬运。`JNI_OnLoad`、`JNI_OnUnload` 按名字认，参数里的 `JavaVM*` 换成 ARM 的。
- **ARM 的 `JNIEnv`**：每线程一个 ARM 可见的对象，函数表里每一项是一个 `hvc` 桩。桥收到后用本线程真正
  的 `JNIEnv*` 调 x86 的同一项。要特别处理的：
  - `Call…Method`、`CallStatic…Method`、`CallNonvirtual…Method`、`NewObject` 的变参形式和 `va_list`
    形式：用 `getMethodShorty(env, mid)` 取 shorty，从 ARM 的寄存器和栈（或 AAPCS64 的 `va_list` 结构）
    取出参数，组成 `jvalue` 数组，调 x86 的 `…A` 形式。
  - `RegisterNatives`：对每个方法由签名得 shorty，造入口，再调真正的 `RegisterNatives`。
    `UnregisterNatives` 原样传：入口不释放（7.2 节）。
  - `GetJavaVM`、`AttachCurrentThread`、`GetEnv`：返回 ARM 的对象。`GetEnv` 要 JVMTI 的版本得 `JNI_EVERSION`：
    它的函数表没有门。
  - AAPCS64 不管窄类型参数和返回值的高位，x86-64 的编译器当它们已扩展到 32 位：桥在两个方向上都补扩展。
- **没有 ARM 一侧的线程**（第 1 步里是主线程以外的全部）调原生方法：抛 `UnsatisfiedLinkError`，返回 0；在上面
  装库得 `NULL` 和错误文字。
- **ARM 的 `JavaVM`**：一个对象，五个函数同样是桩。
- 引用（`jobject` 等）是不透明的值，原样传。

### 7.4 `NativeActivity`

`getTrampoline(handle, "ANativeActivity_onCreate", NULL, 0)`：入口收到 x86 的 `ANativeActivity*`。结构里
`callbacks` 指向一张由应用填写的回调表，framework 之后直接调里面的指针。入口先让 ARM 的
`ANativeActivity_onCreate` 运行（给它一份 ARM 可用的 `ANativeActivity`：`vm`、`env` 换成 ARM 的，其余字段
原样），然后把应用填进表里的每个 ARM 函数指针换成对应签名的 x86 入口。`onSaveInstanceState` 见 6.3 节。

### 7.5 图形：门，不是 arm64 的 guest 驱动

评估过的两条路：

- **arm64 编一份 `runtime/guest/gles`、`guest/vulkan`，在 ARM 一侧直接对 `/dev/dri` 发命令流。** 读到的
  现状：`guest/gles/egl.c` 只有 surfaceless 和 Wayland 两个平台，没有安卓的窗口；安卓的窗口表面要对
  `ANativeWindow` 做 `dequeueBuffer`/`queueBuffer`，那是 x86 一侧 `libgui` 的对象。而且现在跑的安卓镜像
  用的是软件渲染（43-android-devices.md：`ro.hardware.egl=swiftshader`），不是这套驱动。
- **门。** ARM 的 `libEGL.so`、`libGLESv*.so` 是门库，调用落到镜像里 x86 的 `libEGL`/`libGLESv2` 上。
  `ANativeWindow_fromSurface`（`libandroid` 的门）返回的是 x86 的指针，原样传给 `eglCreateWindowSurface`
  的门，x86 的 EGL 拿到真正的窗口：**缓冲队列到 SurfaceFlinger 的路和 x86 应用完全相同，桥不碰它。**
  GLES 的函数几乎都是标量和指针参数，签名从 Khronos 的 `gl.xml` 生成（42-gles.md 已有这份输入的来源记录）。
  要手写的：`glDebugMessageCallback`（回调）、`eglGetProcAddress`/按名字取函数（返回 ARM 的门地址）。

选门。附带的好处：软件渲染器运行时生成的代码现在是 x86 的，直接执行，而不是生成 ARM 代码再翻译
（43-android-devices.md 记着它是 arm64 镜像里慢的地方之一）。以后镜像的 x86 EGL 换成 VMIA 的 guest 驱动
时，ARM 应用自动跟着走。

## 8. 生成器

- 位置：`runtime/tools/gen_bridge.py`，风格同 `tools/gen_gles_procs.py`、`tools/gen_vk_procs.py`。
- 输入（提交在 `runtime/guest/bridge/api/`）：每个门库一个文本文件，一行一个函数：名字、签名串、标记
  （手写、回调、设置 `errno`）。这些文件由人对照 NDK 的头文件和 AOSP 的符号清单（各库的 `*.map.txt`）
  写成并审过；JNI 的表对照 `jni.h`。GLES 的那份由 `gl.xml` 生成后提交。
- 输出（提交，构建和检查不联网、不需要 NDK）：门库的 ARM 汇编（每个函数 `hvc #n; ret`，带 SONAME 和
  符号版本）、桥里的描述表（`n` → 名字、签名）、JNI 桩表。
- 检查 A 里加一条：重新运行生成器，结果与提交的一致。
- 链接用的 libc 外壳（6.1 节）也由它从一份符号名单生成。
- 第 1 步写了 JNI 的表（`api/jni.txt`）和外壳的名单（`api/libc.txt`）；`gen_bridge.py --jni-h FILE` 把前者与一份
  `jni.h` 逐项比对（AOSP 的 `libnativehelper/include_jni/jni.h`：`JNIEnv` 233 项、`JavaVM` 8 项，无差别）。门库的
  输入和输出到第 2 步才有。

## 9. 安装、探测、缺席

- **叠加，不改镜像。** `runtime/tools/build_android_bridge.sh OUT X86_64_ROOT ARM64_ROOT` 生成一棵目录：
  `OUT/system/lib64/libvmia_bridge.so`、`OUT/system/lib64/arm64/`（门库、`vmia_bridge_arm`、`cpuinfo`，以及从
  `ARM64_ROOT` 拷来的 `linker64`、bionic 和 7.1 节"原装"一栏的库）、`OUT/system/etc/ld.config.arm64.txt`、
  改了 2.4 节几行属性的 `system/build.prop`、`system/etc/prop.default`（ReDroid 的
  `ro.dalvik.vm.native.bridge=0` 在这里，只读属性先到先得，所以改原来那行）、`vendor/build.prop`。这棵树就是
  整个镜像之上的可写层：`vmia run --isa aarch64 --root X86_64_ROOT:ro --upper OUT`，两个镜像都不拷贝、不改动。
  不提交任何可执行文件。
- **探测。** 桥的 `isCompatibleWith` 在 zygote 装入它时被调（2.1 节）：打开 `/dev/vmia-isa`，
  `VMIA_ISA_INFO` 的 `version` 为 1 且 `isas` 有 AArch64 位，才返回 `true`，然后关掉设备：zygote fork 时不能
  留着它不认识的描述符。真正用的描述符在应用进程的 `initialize` 里另开。
- **缺席**（同一个镜像跑在真的 Linux 上，或 `vmia run` 没有 `--isa aarch64`）：`open` 得 `ENOENT`，
  `isCompatibleWith` 返回 `false`，`libnativebridge` 关闭桥；系统照常开机，x86 应用不受影响；只带 arm64 库
  的应用仍然装得上（属性里报了这个 ABI），启动后在加载库时得 `UnsatisfiedLinkError`，logcat 里有桥的一行
  说明。和一台桥坏了的 x86 设备相同，不是 VMIA 特有的失败方式。
- **布局规则**（`tools/layout_rules.txt`）：
  `from guest/bridge: guest/bridge guest/gles/sys_linux.h core/fs/isa_abi.h`；`core/fs/isa_abi.h` 只含
  `<stdint.h>`。`sources.txt` 加 `[guest-bridge]`、`[guest-bridge-arm]` 两节和对应的 target；执行器分出来的
  部分要宿主原语，照 AGENTS.md 的规则单独一节（`[isa-aarch64]`），只由有 IR 和 AArch64 前端的 target 列出。
  新的可写全局变量在 `tools/globals.txt` 里注明归属。

## 10. 安全与健壮

设备是 guest 够得着的，面向任何能打开它的进程。

- 它不给进程任何它原来没有的权力：ARM 代码访问内存经同一个 `GuestMemory`（权限照映射），只从可执行的
  内存翻译（`guest_read_code` 要 `GUEST_EXEC`），系统调用经同一个 core、同一套凭据。一个进程本来就能在
  自己的地址空间里执行任意 x86 代码。
- 进来的每个字段都校验（4.3 节的 `EINVAL` 一栏）；`pstate` 只收 NZCV，执行状态固定为 EL0 的 AArch64，
  不能借它进 AArch32 或伪造特权位（AArch32 的信号返回已经有同样的规矩，58-aarch32.md 5.1 节）。
- 结构经 guest 内存的拷贝函数读写，坏地址是 `EFAULT`，不是 worker 的故障。
- 内核里没有随嵌套增长的状态；每线程的翻译器状态大小固定（私有翻译区 2 MiB，`A64_PRIVATE_JIT_BYTES`），
  线程结束即释放。
- 转发位图只影响调用它的进程自己。
- seccomp：4.4 节。ptrace：tracer 看到的是一次 `ioctl`，不能经它改 ARM 状态。
- 共享翻译池的内容来自内核自己读到的代码字节，键是文件身份和偏移，与 arm64 实例相同
  （30-persistent-translations.md）。
- 设备的解析代码（三个结构）加进检查 F 的模糊测试不值得：它们是定长结构，逐字段校验，由单元测试覆盖。
- Linux worker 本来就不是安全边界（AGENTS.md）；设备不改变这一点。

## 11. 各宿主

| 宿主 | 得到什么 |
| --- | --- |
| Linux x86-64 | 全部。第 0–2 步在这里做 |
| Windows x64 | 目标是同样的，但**现在的 Windows x64 worker 不链接 IR、AArch64 前端和 `cross-aarch64-elf`**（`sources.txt` 的 `win32-x86_64-worker`），那里连 arm64 的 guest 都不能跑。第 3 步先要把 IR JIT 的 AArch64 路接进 Windows worker |
| macOS x86_64（Rosetta 或 Intel） | 与 Linux x86-64 同理，`darwin-x86_64-vmia` 同样没有链接 IR 的 AArch64 路；不在本文的步骤里 |
| macOS arm64、Linux arm64、iOS | 不需要：直接跑 arm64 镜像，同架构 |
| WebAssembly | 不适用：那里 guest 本来就全部经 IR 执行，没有"原生的一半" |

core 的两处改动（5.2、5.3 节）和设备在每个宿主上都编译；没有执行器的宿主上设备不出现。`--isa` 由
`run_spec_check` 按 `RunHost.isa_aarch64` 把关：只有 x86-64 Linux 的 worker 置它，别的宿主（macOS、Windows、
WebAssembly、AArch64 Linux）拒绝这个选项并说明原因（只编译过，没有在那些宿主上运行）。

## 12. 分步

每步的验收都分两部分：进检查字母的（不需要安卓镜像），和用安卓镜像手工跑的脚本（镜像不在 CI 里，
同 `tests/android/run_redroid_shadow.sh`；没有镜像时脚本说 SKIPPED）。

| 步 | 内容 | 验收 | 检查 |
| --- | --- | --- | --- |
| 0 | 设备的三个请求；worker 里执行器与引擎外壳分开；`RUN` 到 `HVC`、`FAULT`；ARM 模式的 `svc` 进 AArch64 的表（5.2 节的改动） | `tests/linux/isa_call.c`：x86-64 程序把一段 AArch64 函数（zig 另编成的位置无关代码，作为数据嵌入）映射成可执行，`RUN` 调它：整数和浮点参数与返回值正确；函数里 `svc` 的 `write`、`getpid` 正确；访问坏地址得 `FAULT` 和 SIGSEGV 的 `si_addr`；结构的每条 `EINVAL`、`EFAULT`。没有 `--isa` 时 `open` 得 `ENOENT`。量出一次空的往返的耗时，记进本文。`tests/core/test_isa_dev.c`：校验和拷贝（ASan 下） | L；E |
| 1 | 桥库：ELF 装载、假的初始栈、起一个 ARM 的动态装载器；入口池；JNI 两个方向（含变参、`RegisterNatives`）；转发集合里启动要用的那几个 | 不要安卓的部分：`tests/linux/isa_bridge.c` 扮演运行时，给桥一张假的 JNI 函数表；ARM 一侧用 zig 编的静态 PIE（musl）代替 bionic，验证"在已有进程里起第二个 C 运行时"、两个方向的调用、嵌套（x86 → ARM → 回调 → ARM）。要安卓的部分：`tests/android/run_bridge.sh`：x86-64 ReDroid 10 加叠加层，装一个只带 arm64 库、只做计算的测试应用（源码在 `tests/android/bridge_app/`，JNI 里算哈希并调回 Java），`am instrument` 的输出与 arm64 镜像上的相同。**已做**，结果在本节末 | L；手工 |
| 2 | 线程（5.5 节三种情形）、信号（5.3 节）、fork；门库：`libandroid`、`libnativewindow`、`libjnigraphics`、EGL/GLES、`libOpenSLES` 或 `libaaudio`；`NativeActivity` | 不要安卓的部分：`isa_bridge.c` 加线程（ARM 建线程、x86 线程进 ARM、join、分离）、ARM 处理函数处理 x86 和 ARM 两种模式下到来的信号、被信号打断的 ARM `read` 的 `EINTR` 与重启、ARM 的 SIGSEGV 处理函数拿到 ARM 的 pc。要安卓的部分：一个真实的只带 arm64 库的应用启动到第一屏（`screencap` 非纯色，20 秒内 logcat 无 Fatal signal）；测试应用加一个 `NativeActivity` 画三角形，取色 | L；手工 |
| 3 | 性能：穿越的快路径（让 shadow 引擎直接认这个 `ioctl`，`core/syscall_fast.h` 的做法）、ARM 一侧的 vDSO、把 `memcpy` 一类热点做成门的取舍、共享池的命中；Windows x64 worker 接上 IR 的 AArch64 路，再接设备；`binfmt_misc` 起 arm64 可执行文件；`libvulkan` 等其余门库 | 数字：同一台机器上，同一个应用在 arm64 镜像和桥上的冷启动时间、一个计算基准相对原生的倍数、每次穿越的耗时，交替运行，写进 `tests/perf/results/`。Windows：第 0 步的 `isa_call` 在 wine 下通过；`tests/android/run_redroid_windows.sh` 加叠加层跑第 1 步的测试应用 | L；S；手工 |

每一步结束时更新本文的"状态"和第 16 节。

第 1 步的结果（2026-12-22，4 核的 x86-64 Linux 虚拟机，musl 的 worker）：

- `tests/linux/isa_bridge.c`：第二个 C 运行时起来（堆、stdio、TLS、`errno`、auxv）；一个 25 个参数、八种类型的原生
  方法；`JNIEnv` 里按签名直接转的 153 个函数各调一次，核对编号、每个参数和返回值的扩展；`Call…Method` 的变参、
  `va_list`（含已用掉一部分寄存器的）和 `A` 形式；`RegisterNatives` 600 个；x86 → ARM → x86 → ARM 套 40 层；ARM
  代码运行时来的信号，处理函数里再调原生方法；ARM 代码的故障修好后接着跑；从哪一侧退出，两侧的 `atexit` 都跑；
  ARM 一侧起不来时 `initialize` 返回 `false`；没有 ARM 一侧的线程得异常。
- `tests/android/run_bridge.sh`：测试应用是真的 APK（用 JDK、D8、aapt 和 zig 构建，不用 SDK、NDK），用
  `pm install` 装，包管理器选了 `arm64-v8a`，`am instrument` 在两个镜像上的 17 项结果逐字相同（对 1 MiB 算
  SHA-256 并与 Java 的一致、经 Java 求和、嵌套 30 层、两个方向的异常、`os.arch` 为 `aarch64` 等）。带着叠加层而
  不给 `--isa` 时照常开机，装库得 `UnsatisfiedLinkError`。
- 从 `/dev/vmia-isa` 打开到桥说 ARM 一侧可用，日志里约 0.1 秒（只看了一次，不是测量）。

## 13. 风险（从大到小）

1. **两个 bionic 同处一个进程的未知交互。** 线程收养（5.5 节）依赖 ARM 的 `pthread_create` 在 `clone`
   之外没有别的假设；信号、`atexit`、`fork` 各有一处这样的假设。第 1 步用 musl 的替身验证不了 bionic
   特有的行为，只有安卓镜像上的手工测试能发现。（第 1 步在安卓上跑过主线程的启动、JNI、日志、属性；线程、
   信号、fork 的部分仍未试。）
2. **穿越的开销。** 小而频繁的 JNI 调用（每帧上千次的游戏引擎）可能比全部翻译还慢。第 0 步量了
   （`isa_call --bench 500000`：调一个空的 AArch64 函数，x30 指向 `hvc #0`，每次调用前清并填 832 字节的
   结构；同一轮里交替量设备最便宜的请求 `VMIA_ISA_INFO` 和一次 `getppid`；Intel Xeon 2.1 GHz 的 4 核虚拟机，
   musl 的 worker，机器上还有别的任务在跑）：

   | 负载（1 分钟平均） | 一次往返 | `VMIA_ISA_INFO` | `getppid` |
   | --- | --- | --- | --- |
   | 约 5 | 370–550 ns | 170–240 ns | 140–180 ns |
   | 约 15 | 900–1000 ns | 420–570 ns | 420–490 ns |

   即一次往返约为同一个 worker 里一次普通系统调用的 2.2–3 倍：一次 `ioctl` 的进出，加 832 字节的两次拷贝、
   线格式与翻译器状态的两次互转、每片的 mm 读锁、`hvc` 的陷出。每帧一千次是 0.4–1 ms。没有做任何快路径；
   数字是否够用要第 1 步有了真实的 JNI 调用才知道，第 3 步的快路径（shadow 引擎直接认这个 `ioctl`、只拷贝
   用到的寄存器）仍然留着。
3. **门的覆盖面。** 真实应用会用到清单之外的函数、未公开的库、直接 `dlopen` 系统私有库。每缺一个就是
   一次加载失败。要有一份"应用 → 缺的符号"的记录方式（桥在解析失败时写 logcat）。
4. **core 的两处改动**触及信号投递和系统调用返回，是每个 guest 都走的路。靠现有的检查 L、E 把住不退化。
5. **只有 arm64-v8a。** 相当一部分应用只带 armeabi-v7a 的库（第 15 节第 3 条）。
6. **ARM 代码崩溃时可诊断性差**（5.7 节）。
7. **Android 版本。** 本文只读了 Android 10。11 以后 arm64 的 bionic 可能给堆指针加标记（要让那个
   `prctl` 失败），`NativeBridgeCallbacks` 也有新版本；每个版本要重读接口。
8. **Windows。** 比设想的多一整步（第 11 节）。

## 14. 与最初设想不符的地方

1. **"跑到魔法地址返回"不需要。** 返回和调回 x86 都用 `hvc`，内核没有要保密或保留的地址。
2. **"内核按线程当前的模式选系统调用 ABI"比听起来深。** 选表本身是一行（`handle_syscall`）；但 core 有
   60 处经 `process->abi` 取 ABI，且 `abi/guest_abi.h` 明写一个 worker 只有一种 `GuestContext`。需要 5.2 节
   的"按调用的 ABI"。
3. **"信号在 ARM 模式到达 x86 处理函数及反过来时的帧"**：选择了不存在跨指令集的帧（5.3 节），代价是
   core 的投递要分成两半，以及桥要合成 ARM 的 `ucontext`。
4. **"`pthread_create` 要在 x86 一侧建线程"不能靠替换 ARM bionic 的函数做到**：原装 arm64 镜像的 bionic
   不是为桥编的。改在 `clone` 系统调用这一层接手；x86 建的线程进 ARM 则要"收养"，这是设想里没有的一块。
5. **起 ARM linker 还要解决它的配置**：它按 `/proc/self/exe` 和镜像的 `ld.config` 找库，会找到 x86 的。
   需要转发几个按路径的调用（5.8 节）。
6. **复用 arm64 的 `guest/gles`、`guest/vulkan` 不成立**：它们没有安卓窗口平台，现在的安卓镜像也不用
   它们（7.5 节）。图形用门。
7. **Windows x64 现在跑不了任何 AArch64 代码**（第 11 节），"第 3 步在 wine 下"之前要先接 IR 的路。
8. **安卓镜像的验收进不了检查字母**：镜像不在 CI 里。每步分成"字母里的替身"和"手工的安卓脚本"。
9. **Android 10 要求桥的接口版本至少为 3**，`libnativeloader` 实际用到版本 5 的 `getExportedNamespace`。
10. **AOSP 自己会在应用进程里绑定挂载 `/proc/cpuinfo`**，需要挂载命名空间里对 procfs 文件的绑定挂载。

**第 0 步**做的时候与上文设计不同的地方（正文相应的小节里都已写明）：

11. **ARM 代码在 `RUN` 的 `ioctl` 结束之前跑，不是之后**；线格式的状态在一次 `RUN` 期间由 core 拿着
    （`KernelTask.isa`）。原因和做法见 5.1 节第 4 条。
12. **"按调用的 ABI"没有动 `process->abi` 的任何一处。** ARM 模式的调用不带寄存器，需要跟着调用走的只有
    按机器取布局和取值的四处（5.2 节）。
13. **信号投递没有分成两半**：被打断的 ARM 调用先按"重启"写回，进处理函数时由一个钩子改成 `EINTR`
    （5.3 节）。
14. **`SIGNAL` 可能是虚的**：凡是线程该回 x86 的事都让 `RUN` 返回，调用者一律再 `RUN`（4.3 节）。
15. **`FAULT` 的 `exit_info` 多带了 `si_code`**（高 16 位），桥不必从信号帧里另取。
16. **`fpcr`/`fpsr` 不校验**：没有"翻译器不认的位"这回事，`msr` 收什么这里收什么。
17. **`clone`、`execve`、`rt_sigreturn` 不转发时得 `ENOSYS`**，不是照做：内核没有 ARM 的寄存器可让新线程、
    新程序起步。
18. **执行后端的转发在 core**（`exec_hooks_also`，第二听者），从进程一开始就接上，不是第一次 `RUN` 之后
    （5.1 节第 2 条）。
19. **转发位图 fork 时是副本**，不与父进程共用（4.1 节）。
20. **执行器没有分出文件**，也没有新的 `sources.txt` 段（5.1 节第 1 条）。
21. **`RUN` 在 vfork 的子进程里得 `EBUSY`**（4.3 节）：子进程借用父线程，结束时寄存器要还回去；安卓的
    `posix_spawn` 子进程在 `execve` 之前不跑 ARM 代码。
22. **`hwcap` 来自默认的 AArch64 模型**，不随实例的 `--cpu`（那是 x86-64 的）（4.2 节）。

**第 1 步**：

23. **不需要重定向路径**（第 5 条说错了）：ARM linker 自己先找 `ld.config.arm64.txt`；以 `linker64 程序` 起它时不读
    `/proc/self/exe`。于是没有重定向表，`openat` 等四个调用不转发，桥也只装载一个 ELF 对象（5.8、6.2 节）。
24. **入口不释放**，`UnregisterNatives` 原样传，不用 `getNativeMethods`（7.2、7.3 节）。
25. **设备开两次**：`isCompatibleWith` 里开了就关，`initialize` 里再开（第 9 节）。
26. **启动期间 ARM 一侧登记信号处理函数报告成功但不生效**：是 linker 自己的崩溃处理函数，拒绝会让它在日志里抱怨；
    ARM 代码崩溃由进程自己的 debuggerd 处理。启动以后的登记得 `ENOSYS`（4.4 节），第 2 步改成 5.3 节的做法。
27. **叠加层铺在整个镜像上**，不是 `/system` 上：属性文件有一份在 `/vendor`；`--upper` 只配 `--root`（第 9 节）。
28. **ICU 要单独一个命名空间和目录**：`libnativeloader` 只在有名为 `runtime` 的命名空间时才给应用链上 `libicuuc`、
    `libicui18n`（5.8 节）。
29. **`am` 要 init 给的环境变量**：`vmia exec` 不继承它们，没有 `BOOTCLASSPATH` 时 `app_process` 起不来虚拟机、
    状态却是 0。`run_bridge.sh` 从镜像的 `init.environ.rc` 取。
30. **`/dev/binder` 的 `close` 没有叫醒本进程正在读它的线程**：这是 core 里原有的缺陷（`core/fs/binder.c`，Linux 的
    `binder_flush`），`am instrument` 因此跑完不退出。随第 1 步修了，测试在 `tests/android/binder_interrupt.c`。

## 15. 要项目负责人定的

已定（2026-12-22）：第 1 条，开关手动（`--isa aarch64`，默认关），不由内核识别安卓镜像，要省事就写进
安卓的启动脚本；第 3 条，先做 arm64-v8a，armeabi-v7a 排在 64 位跑通之后；第 7 条，ARM 的系统库先由用户
提供的 arm64 镜像取，随发行物分发留到功能稳定后，分发前逐个核对许可。其余各条未定。

1. **命令行开关的名字和默认值。** 本文用 `vmia run --isa aarch64`，默认关。是否对安卓镜像自动打开？
2. **设备的名字和编号**（`/dev/vmia-isa`，10:241，类型字节 `0xB7`）。还是并入 `/dev/vmia`，作为它的
   `ioctl`？本文分开，因为 `/dev/vmia` 是按行的文本协议。
3. **armeabi-v7a。** AArch32 前端已经有（58-aarch32.md）。32 位 ARM 的应用要跑在 32 位的 x86 zygote 里
   （IA-32 进程里的 AArch32 模式，指针都是 4 字节），是同一个设计的第二个实例。排在第 3 步之后，还是因为
   应用覆盖面提前？
4. **seccomp 的取舍**（4.4 节）：按等价的 x86-64 调用过滤，需要一张对应表。接受，还是第一版在 ARM 模式
   跳过过滤并写明？
5. **`vfork` 当 `fork`**（5.10 节）是否可接受为第一版的行为。
6. **叠加层怎样交给用户**：脚本生成目录（本文），还是像 GPU 驱动那样由 core 在启动时注入
   （`core/fs/gpu_driver.h`）？后者做不到 ARM 的 bionic 那部分，它们来自用户提供的 arm64 镜像。
7. **ARM 的系统库从哪个 arm64 镜像取、能否随发行物分发**：是许可和发行的问题，不是技术问题。
8. **`hvc` 作为门指令**：是否接受"在 ARM 模式里改变一条本来会 SIGILL 的指令的含义"。

## 16. 没有验证的

运行过的有：第 0 步的 `tests/linux/isa_call.c`、`tests/core/test_isa_dev.c` 和第 13 节第 2 条的计时；第 1 步的
`tests/linux/isa_bridge.c` 和 `tests/android/run_bridge.sh`。都在 x86-64 Linux 上。下面两段"第 0 步之后""第 1 步
之后"列出它们没有覆盖的。第 2 步以后的内容没有运行过任何东西：除了下面两类读自源码的事实，其余都没有验证。

读自 VMIA 源码的（文件已在正文注明）：引擎的选择和接口、`a64_jit_*` 的结构、`GuestSyscall.abi`、
`process->abi` 的使用处数、执行后端的钩子、`/dev/vmia` 的登记方式、guest 驱动的构建和布局规则、
快照的拒绝写法、Windows x64 worker 的链接清单、`guest/gles` 的平台。

读自 AOSP `android-10.0.0_r47` 的（路径已在正文注明）：第 2 节的全部；7.1 节的库清单；`NativeActivity`
的 `free`。

没有验证的，逐条：

- 开机的 54 秒和 16 秒是转述的，本文没有复测；所有收益都是估计。
- （第 1 步补上的测试：ARM 代码往 shadow 引擎写保护着的页（x86 代码所在的可写页）里写，下一次调用执行的是新
  代码，`isa_call.c` 的 `test_write_code`。）
- （第 0 步已验证，不再是未知：`hvc` 确实译成带指令字的 `IR_TRAP_ILLEGAL`；执行器能在 x86-64 进程的
  `GuestMemory` 上工作，与 shadow 引擎同处一个进程；库的提示窗口不需要；一次穿越的耗时见第 13 节。）

第 1 步之后仍然没有验证的：

- 主线程以外的线程、ARM 建的线程、ARM 的信号处理函数、fork：第 2 步。真实应用几乎都要其中之一，所以第 1 步
  还跑不了它们。
- 库留在 APK 里不解压（`extractNativeLibs=false`，`base.apk!/lib/arm64-v8a`）：`isSupported` 认得这种路径，
  `isa_bridge.c` 验了判断，没有在安卓上装过。
- 应用自己 `dlopen`、C++ 库（`libc++_shared.so`）、C++ 异常、ELF TLS；`libicuuc`、`libz`、`libsync` 拷来了，
  测试应用只用到 `libc`、`libm`、`liblog`。
- 主线程上 ARM 的 `pthread_getattr_np`：bionic 对主线程从 `/proc/self/maps` 里找内核记的栈，会给出 x86 的栈。
- `NativeBridgeItf` 里没有调用者走到的：`loadLibrary`（不带命名空间的）、`unloadLibrary`、`initAnonymousNamespace`、
  信号处理函数，只在 `isa_bridge.c` 里跑过。
- 不是未验证，是**不行**：`/proc/cpuinfo` 的绑定挂载失败（`libnativebridge` 记 `Not a directory`），VMIA 还没有
  文件的绑定挂载（43-android-devices.md）。应用读到的是 x86 的 `/proc/cpuinfo`；经 `getauxval` 判断特性的不受影响。
- 桥对镜像其余部分的影响只看了开机和测试应用。

第 0 步之后仍然没有验证的：

- 穿越的耗时只在一台有别的负载的 4 核虚拟机上量过，没有和原生比，没有进 `tests/perf/results/`。
- 线程在 ARM 模式里时被 `SIGSTOP`/`SIGCONT`、被 `ptrace` 附加、进程被冻结（`vmia snapshot` 的拒绝一项
  经过了冻结和解冻，别的没有测）。
- seccomp 过滤器下的 ARM 调用（4.4 节：没有对应表，没有测）；`ptrace` 追踪下的 ARM 调用。
- ARM 模式里的 `exit`、`exit_group`，别的线程 `execve` 或 `exit_group` 时正在 ARM 模式的线程：代码路径
  与停在系统调用里的线程相同，没有专门的测试。
- `--debug window`（一个宿主进程里多个 guest 进程）下的设备：写了（`isa_open` 的 `forked`），没有跑。
- 检查 K（LeakSanitizer、UBSan 的 worker）没有带着 `isa_call` 跑过。
- `--isa` 实例里每次改地址空间多出的一次失效通知的开销（5.1 节第 2 条），以及它对不用设备的进程
  （安卓的 system_server）的影响：没有量。
- FPCR 的舍入模式、FPSR 的累积标志在标量浮点上不起作用：是翻译器已知的缺陷（90-known-defects.md），
  ARM 模式原样继承，`isa_call.c` 不测。
- AArch64 Linux、macOS、Windows、WebAssembly 宿主：`--isa` 的拒绝和设备的代码只编译过。

第 1 步以后的：

- ARM linker 在已有进程里启动：它是否还读别的进程级状态（`/proc/self/maps`、`AT_EXECFN`、
  `personality`）；`ld.config` 的重定向是否足够；它对 `/proc/self/exe` 指向的文件有没有别的要求。
  `linker_config.cpp` 没有读。
- 原装 arm64 镜像的 bionic 里 `__BIONIC_WEAK_FOR_NATIVE_BRIDGE` 的符号是不是弱的。
- ARM 的 `pthread_create` 在 `clone` 被接手时能否用于"收养"（5.5 节第三条）；`__pthread_start` 之前之后
  有没有依赖"自己是新内核线程"的地方。
- bionic 不用 robust list；`siginfo_t` 在两种架构上布局相同；ARM 的 bionic 给每个线程登记备用栈的细节。
- （第 1 步已验证，不再是未知：从 ARM 宿主程序拿到的 `android_create_namespace` 等被 linker 接受；用只有符号名的
  外壳链接、由 zig 产出的 x86-64 和 arm64 库，bionic 的两个 linker 都能按无版本的引用解析；`jni.h` 的表核对过，见
  第 8 节；属性在 `system/build.prop`、`system/etc/prop.default`、`vendor/build.prop`，叠加层铺在整个根上可用。）
- sigchain 对桥经 `sigaction` 登记的处理函数与 `getSignalHandler` 的处理函数并存时的顺序，只读了
  `sigchain.cc` 的一部分。
- ReDroid 10 的 x86-64 镜像：SELinux 是否在强制（决定设备节点的标签和 seccomp 是否生效）。
- 包管理器对同时带 x86-64 和 arm64 库的应用的选择顺序，只读了 `NativeLibraryHelper.java` 的入口，没有读
  `PackageManagerService` 里的调用处。
- 门库的范围：7.1 节的分类是按库的性质推断的，没有拿任何真实应用的导入表核对过。
- Windows x64：IR 的 x86-64 发射器产出的代码和它调用的辅助函数在 Windows 的调用约定下能否工作。
- 除 x86-64 Linux 以外没有在任何宿主上跑过；macOS、Windows 连编译都没有。
