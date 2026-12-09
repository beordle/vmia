# 待办

本文列出以后要做的事：要验证的、要补的、要查的。它们大多不改结构，所以不在 [23-roadmap.md](23-roadmap.md)。已知的错误行为在 [90-known-defects.md](90-known-defects.md)，本文只引用它，不重复它。

做完一项就从本文删掉。如果做出来和这里写的不一样，就去改相应的设计篇。每项都写明需要什么条件：能在 Linux / macOS 本机做的写「本机」，要别的机器的写出是哪种机器。

状态已同步至 `main`（跨平台能力矩阵见 `tests/matrix/CAPABILITY_MATRIX.md`）。

## 1. 只编译过、没在目标原生宿主运行过的

- **Windows ARM64（要一台 ARM64 的 Windows 机器）。** 交叉编译与链接已通过（`moon run vmia:build-win32-arm64`），但从未在真机运行过。它与 x64 共用 `host/win32/guest.c`，`first_safe_point`、execve、vfork、fork、`vmia exec`、`vmia images`、gdb、gui/gpu/audio 均已接入，待实机验证。
- **真 Windows x64（要一台 x64 Windows 机器）。** 只在 Wine 下跑过。待真机确认：
  - AppContainer 里 `-p` 发布的端口能否被 `127.0.0.1` 上的宿主客户端连到（10-network.md）；
  - gdb、原生 Win32 `--gui` 窗口、`vmia images`；
  - Go 的异步抢占（90-known-defects.md 末尾）。
- **iOS 真机（要 iPhone 真机）。** `VMIA.xcframework`（`ios-arm64` + `ios-arm64-simulator`）与 SwiftUI 示范 App（`runtime/embed/ios/`）已编译通过，且在 iOS Simulator 无 JIT 实测通过 smoke / fork+exec / 4 线程 / PTY / AudioQueue / EAGL / Wayland / 三向热迁移；真机（`ios-arm64`）尚未实跑。
- **WebAssembly 分页窗口在 Safari 和 iPhone 上**（要 Mac Safari 或 iPhone）。已在 Node 与无头 Chromium 跑通，需在 Safari / WKWebView 下跑 `lazy_memory.c`、`page_protection.c`、`mixed_chunks.c` 并测量页面内存。
- **Linux `--gpu`（EGL / Mesa llvmpipe）**（要带 Mesa `libEGL`/`libGLESv2` 的 Linux 环境）。`gles_egl.c` 已编译通过，尚未实跑。

## 2. 要补的代码

- **macOS 把 TCP 传输停在 broker 上的那套机制**（要 Mac）。涉及 `tcp_park_transport`、`tcp_attach_transport`、`tcp_borrow_transport`、`KernelSocketState.tcp_native_hold`，以及 `Instance.hold_guarded_handle` 和 `KERNEL_BROKER_HOLD_GUARDED`。需先在 Mac 上确认已绑定、未监听的 TCP socket 在 fork 后的行为，再决定删除或保留。
- **AArch64 引擎测试里的调试器全停测试**（本机）。`tests/arch/aarch64/engine_debugger.h` 仍将全停打成桩，`kernel_debug_stop_others` 在 AArch64 引擎上尚未有专项单测。
- **Rosetta `program_x86_64.c` 直接映射 ELF 文件页**（要 Mac）。目前仍把 ELF 整份复制到内存（90-known-defects.md）；改走 `kernel_image_load` 时需处理 `.bss` 尾部清零与 `VM_PROT_COPY` 私有写时复制的交互。
- **WebAssembly 内存的三项缺口**（本机；34-wasm.md 4.0 节）：
  - 块池满时把冷块换出到 OPFS 或 IndexedDB，`slot` 置 0，访问时读回；
  - 私有文件映射在 `MADV_DONTNEED` 之后读回原文件字节而非全零；
  - 共享文件映射（`MAP_SHARED` 文件 / `shmat`，目前返回 `ENODEV`）。

## 3. 要查的

- **Wine 下 `wine_share` 的四个失败**（有 Wine 环境即可）。`patch`、`rejoin` 及其 `-unshared` 报 `"the thread never ran the patched code"`（`runtime/tools/wine_share.sh` 与 `tests/linux/share.c`）。
- **检查 K（LeakSanitizer）在容器里的误报**（Linux 容器）：shadow 引擎分配报告附带 `"Running thread … was not suspended. False leaks are possible"`，需进一步确认。
- **检查 L 的三个既有失败**（Linux 容器）：`part-shared`、`shell-import-run`、`shell-import-run-stdout`。

## 4. 还没有的功能

- `ptrace` 第 4 步：单步、调试寄存器、`NT_X86_XSTATE`（32-ptrace.md 第 5 节）。
- `CLOCK_PROCESS_CPUTIME_ID` 和 `CLOCK_TAI` 上的 `clock_nanosleep`（90-known-defects.md）。
- 实例内的组播回送（38-loopback.md 第 5 节）。

## 5. 要部署的

- **wisp.me 页面更新**（需确认后执行 `sh runtime/embed/web/cloudflare/deploy.sh`）。

## 6. 性能

- 建进程是最慢的：fork 约为原生的 10 倍，fork+exec 约 20 倍（AGENTS.md "Known sharp edges"）。shell 密集场景下最明显，优化需用 `tests/perf/` 交替跑出与原生的比值。

## 7. 没合进 main 的分支

- 远端 `handoff/` 目录记录了未合入的实验性分支（x86-64 块桶按需翻倍、调研文档等），按需评估合并或清理。
