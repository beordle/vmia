# VMIA 跨平台能力基线与对齐矩阵（`arm64 / amd64 × Linux / macOS / iOS / Windows / WASM`）

本表是 **全平台能力对齐** 的指导基线：以统一的能力项为行、以 `Host × ISA` 为列，严格区分「已实测通过」「仅编译未实测（compiled only）」「部分/降级」「未实现」，并将每一项映射到 `moon.yml` 的本地自动化验收格。

图例：
- `✅`：已实现且在本机/对应宿主（或 QEMU / iOS Simulator / Wine）实测通过
- `🟡`：已实现且交叉编译/链接通过，但尚未在目标原生宿主实测（`compiled only`）
- `⚠️`：部分支持或存在降级路径（见备注）
- `❌`：尚未实现

---

## 1. 全平台能力对齐总表

| 能力基线项 | Linux amd64 | Linux arm64 | macOS arm64 (`shadow`) | macOS arm64 (`hv`) | macOS Rosetta (`amd64`) | iOS arm64 (`threaded`) | Windows x64 (`amd64`) | Windows arm64 (`arm64`) | WASM (`amd64`) | 统一验收命令 / 格 |
| --- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | --- |
| **1. 编译链接 (`-Werror`)** | ✅ (`build_linux.sh`) | ✅ (`--arch aarch64`) | ✅ (`build_macos.sh`) | ✅ (`build_macos.sh` + `hv.plist`) | ✅ (`build_macos_rosetta.sh`) | ✅ (`build_ios.sh --xcframework`) | ✅ (`build_windows.sh`) | 🟡 (`--arch aarch64`) | ✅ (`build_wasm.sh`) | `moon run vmia:build-all vmia:build-ios-xcframework` |
| **2. Smoke (`busybox` ELF)** | ✅ (QEMU 6.12) | ✅ (QEMU HVF 6.12) | ✅ | ✅ | ✅ | ✅ (iOS Sim no-JIT; 真机 🟡) | 🟡 (Wine `S` ✅) | 🟡 | ✅ (Node/Browser) | `live-linux-*-qemu` / `live-macos` / `live-ios-sim` / `live-wasm-node` |
| **3. `fork` + `pipe` + `execve`** | ✅ (QEMU 6.12) | ✅ (QEMU HVF 6.12) | ✅ | ✅ (单 VM 多 `TTBR0_EL1`) | ✅ | ✅ (iOS Sim in-proc) | 🟡 (Wine `S` ✅) | 🟡 | ✅ (in-proc) | `fork+exec` |
| **4. 多线程 (`pthread`/TLS/`mprotect`)** | ✅ (QEMU 6.12) | ✅ (QEMU HVF 6.12) | ✅ | ✅ (M:N `hv_vcpu` 池) | ✅ | ✅ (iOS Sim 4 线程) | 🟡 (Wine `S` ✅) | 🟡 | ⚠️ (M:1 单核分片) | `threads` (`threads_test.c`) |
| **5. Rootfs Pack (`--root *.pack` / `:ro`)** | ✅ (QEMU 6.12) | ✅ (QEMU HVF 6.12) | ✅ | ✅ | ✅ | ✅ (iOS Sim) | 🟡 | 🟡 | ✅ | `live-darwin-pack` / `live-linux-*-qemu` / `live-ios-sim` |
| **6. 空根 (`--empty-root`)** | ✅ | ✅ | ✅ | ✅ | ✅ | 🟡 | 🟡 | 🟡 | ❌ | `RunHost.empty_root` |
| **7. 同机 Snapshot / Restore** | ✅ (QEMU 6.12) | ✅ (QEMU HVF 6.12) | ✅ (`sh`↔`hv`) | ✅ (`hv`↔`sh`) | ✅ | ✅ (iOS Sim `vmia_ios_snapshot`) | 🟡 (Wine `M` ✅) | 🟡 | ✅ (Node `wasm-self`) | `live-darwin-migrate` / `live-ios-sim` / `live-wasm-node` |
| **8. 跨 OS 双向热迁移** | ✅ (↔ Rosetta, 含 PTY) | ✅ (↔ macOS `sh`/`hv` / iOS, 含 PTY & `run -t`) | ✅ (↔ Linux / iOS, 含 PTY & `run -t`) | ✅ (↔ Linux / iOS, 含 PTY) | ✅ (↔ Linux / WASM, 含 PTY) | ✅ (iOS Sim ↔ macOS / Linux) | 🟡 (`GuestAbi` 统一 arena) | 🟡 (`GuestAbi` 统一 arena) | ✅ (↔ Rosetta `core-layout` / `--lazy`) | `moon run vmia:live-cross-migrate` |
| **9. GPU (`--gpu`, `capset 25`)** | ✅ (QEMU Mesa llvmpipe) | ✅ (QEMU Mesa llvmpipe) | ✅ (`gles_cgl.c`) | ✅ (`gles_cgl.c`) | ✅ (`gles_cgl.c`) | ✅ (iOS Sim `gles_eagl.c`) | ✅ (Wine `gles_wgl.c`) | 🟡 (`gles_wgl.c`) | ✅ (WebGPU/WebGL2) | `gl_triangle.c` |
| **10. Audio (`--audio`, `/dev/dsp`)** | ✅ (QEMU `virtio_snd` 直连 ALSA) | ✅ (QEMU `virtio_snd` 直连 ALSA) | ✅ (`audio_aq.c`) | ✅ (`audio_aq.c`) | ✅ (`audio_aq.c`) | ✅ (iOS Sim `audio_aq.c`) | ✅ (Wine `audio_winmm.c`) | 🟡 (`audio_winmm.c`) | ✅ (WebAudio) | `audio_beep.c` |
| **11. Display / Wayland (`--gui`)** | ✅ (`headless` QEMU / `display_x11` 🟡) | ✅ (`headless` QEMU / `display_x11` 🟡) | ✅ (`display_cocoa`+headless) | ✅ (`display_cocoa`+headless) | ✅ (`display_cocoa`+headless) | ✅ (iOS Sim `gui_darwin`+`VmiaIosCallbacks.display_hal`) | 🟡 (`display_win32`+headless) | 🟡 (`display_win32`+headless) | ✅ (`?gui=` Canvas) | `wl_window.c` |
| **12. Network (`--egress` / `-p`)** | 🟡 (Linux `L` ✅) | 🟡 | ✅ (直连/代理) | ✅ (直连/代理) | ✅ | 🟡 (`CFNetwork`/socket) | 🟡 (Wine `N` ✅) | 🟡 | ⚠️ (Wisp TCP+DNS, 无通用 UDP) | `tests/net/run.sh` / `wisp` |
| **13. GDB/LLDB (`--debug gdb=`)** | ✅ (QEMU `$g`/`$s`/`$c`) | ✅ (QEMU `$g`/`$s`/`$c`) | ✅ (`shadow` RSP) | ✅ (HW single-step) | ✅ (`rosetta` RSP) | ❌ | 🟡 (`x86_shadow`) | 🟡 (`aarch64_shadow`) | ❌ | `live-darwin-gdb` / `live-linux-*-qemu` |
| **14. `run -t` / `run -d` / `exec [-i] [-t]`** | ✅ (QEMU `core/tty` + resize) | ✅ (QEMU `core/tty` + resize) | ✅ (`core/tty` + resize + `ps`/`stop`) | ✅ (`core/tty` + resize) | ✅ (`core/tty` + resize) | ✅ (`core/tty` 沙盒 PTY) | 🟡 (`core/tty` + Console resize) | 🟡 (`core/tty` + Console resize) | ✅ (`core/tty` + `vmia.resize`, 单实例) | `live-darwin-detach-exec` / `live-linux-*-qemu` / `live-ios-sim` |
| **15. 多镜像管理 (`images`/`import`/`pull`/`rm`/`run <img\>`)** | ✅ (`core/fetch`+CLI) | ✅ (QEMU 实测) | ✅ (`live-darwin-images`) | ✅ | ✅ | 🟡 (`core/fetch` 已链入) | ✅ (Wine `import`→`ELFROOT3` ✅) | 🟡 (`ELFROOT3` compiled) | ❌ (外部传 pack) | `live-darwin-images` / `live-linux-aarch64-qemu` |
| **16. 多进程快照 + COS 懒加载 + 零 Drain 增量 + `VMIAPC01` Post-copy 排空** | ✅ (QEMU `LX1`–`LX5`) | 🟡 | ✅ (`fixed_native` + `bg_fetch`) | ✅ (`fixed_native` + `bg_fetch`) | ✅ (`MP1`–`MP7`, `LM1`–`LM6`) | 🟡 | 🟡 (`postcopy_tcp` + `bg_fetch` compiled) | 🟡 | ✅ (`MP1`–`MP7`, `LM1`–`LM6`, 无 SAB 异步 + `?postcopy=`, ESP32 QEMU `ESP1`–`ESP2` ✅) | `moon run vmia:live-snapshot-matrix` |

---

## 2. 已完成的跨平台大一统里程碑

1. **统一客户机地址空间单一真源（`GuestAbi.arena_start/end`）**：
   - `x86-64` 统一 `[16 TiB, 80 TiB)`，`aarch64` 统一 `[0x8000000000, 0x8200000000)`；Linux (`x86_64` / `aarch64`)、macOS (`shadow` / `hv` / `Rosetta 2`)、Windows (`x64` / `ARM64`)、WASM (`--debug core-layout`) 全部从 `GuestAbi` 读取统一布局，无硬编码分叉。
2. **全平台 `core/tty/` 终端大一统 + 无损 PTY 跨 OS 热迁移（零宿主 `openpty()`）**：
   - 全仓库彻底清零 `openpty()` / `posix_openpt()` 与旧 macOS 宿主 PTY 代理；Linux、macOS、Windows（含动态 Console resize）、iOS、WASM、ESP32（UART 串口控制台）全部统一走零宿主依赖的 `core/tty/` + `KERNEL_SNAPSHOT_FILE_PTY` + `kernel_pty_attach_console()`。
   - `moon run vmia:live-cross-migrate` 实测覆盖 `Linux aarch64 ↔ macOS shadow/hv`（含 `pty_migrate_test` 与 `vmia run -t` 首进程热迁移）、`Linux x86_64 ↔ macOS Rosetta`（含 PTY）、`WASM ↔ macOS Rosetta`。
3. **Linux 静态 musl 直连内核 ALSA PCM（`/dev/snd/pcmC0D0p` ioctl）+ QEMU `virtio-sound-pci` + Mesa llvmpipe `--gpu` + GDB-RSP 实测**：
   - `live-linux-x86_64-qemu` 与 `live-linux-aarch64-qemu` 均在 QEMU Alpine 6.12 中实测通过 `--audio`（`audio_beep` 16800 帧）、`--gpu`（`build_linux.sh --dynamic` + `gles_egl.c` 无头 `EGL_PLATFORM_SURFACELESS_MESA` + Mesa 24.2.8 llvmpipe，`gl_triangle` 精确像素）与 `--debug gdb=PORT`（`$g`/`$s`/`$c` + `$T05` + `$W00`）。
4. **Apple Silicon `hv_aarch64` 纯硬件 M:N 调度器 + 每进程独立 `TTBR0_EL1`**：
   - 支持多线程、原地 `execve`、纯硬件进程内 `fork`、硬件单步 GDB-RSP 以及 `hv ↔ shadow ↔ Linux aarch64` 双向迁移。
5. **iOS arm64 无 JIT 静态库 + `VMIA.xcframework` + SwiftUI 示范 App**：
   - 真 Xcode SDK 编译双切片（`ios-arm64` + `ios-arm64-simulator`），在 iOS Simulator 上无 JIT 实测通过 smoke / fork+exec / 4 线程 / `core/tty` PTY / AudioQueue / EAGL GLES3（`255 0 0 255` 精确像素）/ Wayland。

---

## 3. 剩余待补齐项

- **Windows 原生宿主（非 Wine）与 Windows ARM64 实测**。
- **iOS 真机（`ios-arm64`）与 SwiftUI Demo App 实机运行**（当前为 `compiled only`；iOS Simulator 已实测）。
- **`fork` / `fork+exec` 性能优化**。

---

## 4. 统一本地验证入口（`moon`）

```sh
# 1. 快速回归（布局 + core/gles ASan 单测 + JS 语法 + 双架构 guest GLES 驱动）
moon run vmia:check-quick

# 2. 全平台并行编译（wasm + linux x64/arm64 + win x64/arm64 + macos arm64/rosetta + ios device/sim）
moon run vmia:build-all

# 3. 本机实测基线（WASM Node + macOS arm64 shadow/hv/migrate + Rosetta + iOS Simulator）
moon run vmia:live-wasm-node vmia:live-macos vmia:live-ios-sim

# 4. Linux 双架构 QEMU 实测（含 virtio_snd --audio、--debug gdb=PORT、--gui、exec -t、snapshot）
moon run vmia:live-linux-x86_64-qemu vmia:live-linux-aarch64-qemu

# 5. 全向跨 OS 热迁移实测（Linux aarch64 <-> macOS shadow/hv + Linux x86_64 <-> Rosetta + WASM <-> Rosetta）
moon run vmia:live-cross-migrate

# 6. 多进程懒快照 / 零 Drain 增量 / VMIAPC01 Post-copy 排空 / Linux+ESP32 QEMU 实测矩阵
moon run vmia:live-snapshot-matrix
```
