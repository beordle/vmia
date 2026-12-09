# VMIA 跨平台能力基线与对齐矩阵（`arm64 / amd64 × Win / Mac / Linux / WASM`）

本表是 **存量全平台能力对齐** 的指导基线：以统一的能力项为行、以 `Host × ISA` 为列，区分「已实现并实测」「仅编译未实测」「部分/降级」「未实现」，并将每一项映射到 `moon.yml` / `tests/matrix/run.sh` 的自动化验收格。

图例：
- `✅`：已实现且在本机/对应宿主实测通过
- `🟡`：已实现且交叉编译/链接通过，但尚未在目标原生宿主跑通（`compiled only`）
- `⚠️`：部分支持或存在降级路径（见备注）
- `❌`：尚未实现

---

## 1. 全平台能力对齐总表

| 能力基线项 | Linux amd64 | Linux arm64 | macOS arm64 (`shadow`) | macOS arm64 (`hv`) | macOS Rosetta (`amd64`) | Windows x64 (`amd64`) | Windows arm64 (`arm64`) | WASM (`amd64`) | 统一验收命令 / 格 |
| --- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | --- |
| **1. 编译链接 (`-Werror`)** | ✅ (`build_linux.sh`) | ✅ (`build_linux.sh --arch aarch64`) | ✅ (`build.sh`) | ✅ (`build.sh` + `hv.plist`) | ✅ (`build_rosetta_macos.sh`) | ✅ (`build_windows.sh`) | 🟡 (`--arch aarch64`) | ✅ (`build_wasm.sh`) | `moon run vmia:build-all` |
| **2. Smoke (`busybox` ELF)** | ✅ (QEMU Alpine 6.12) | ✅ (QEMU HVF 6.12) | ✅ | ✅ | ✅ | 🟡 (Linux Wine `S` ✅) | 🟡 | ✅ (Node/Browser) | `smoke` |
| **3. `fork` + `pipe` + `execve`** | ✅ (QEMU Alpine 6.12) | ✅ (QEMU HVF 6.12) | ✅ | ⚠️ (子进程落 `shadow`) | ✅ | 🟡 (Wine `S` ✅) | 🟡 | ✅ (inprocess) | `fork+exec` |
| **4. 多线程 (`pthread`/TLS/`mprotect`)** | ✅ (QEMU Alpine 6.12) | ✅ (QEMU HVF 6.12) | ✅ | ✅ (多 `hv_vcpu`) | ✅ | 🟡 (Wine `S` ✅) | 🟡 | ⚠️ (M:1 单核分片) | `threads` (`threads_test.c`) |
| **5. Rootfs Pack (`--root *.pack`)** | ✅ (QEMU Alpine 6.12) | ✅ (QEMU HVF 6.12) | ✅ (`imagefs`+tmpfs/`:ro`) | ✅ (`imagefs`+tmpfs/`:ro`) | ✅ (`imagefs`+tmpfs) | 🟡 | 🟡 | ✅ | `live-darwin-pack` / `live-linux-*-qemu` |
| **6. Snapshot / Restore / 热迁移** | ✅ (↔macOS Rosetta ✅) | ✅ (↔macOS `sh`/`hv` ✅) | ✅ (`sh`↔`hv`↔Linux ✅) | ✅ (`hv`↔`sh`↔Linux ✅) | ✅ (↔Linux x64 ✅) | 🟡 (Wine `M` ✅) | 🟡 | ⚠️ (仅单向/未接全) | `live-cross-os-migrate` |
| **7. GPU (`--gpu`, `capset 25`)** | 🟡 (`gles_egl.c`) | 🟡 (`gles_egl.c`) | ✅ (`gles_cgl.c`) | ✅ (`gles_cgl.c`) | ✅ (`gles_cgl.c`) | ✅ (Wine `gles_wgl.c`) | 🟡 (`gles_wgl.c`) | ✅ (WebGPU/WebGL2) | `gpu` (`gl_triangle.c`) |
| **8. Audio (`--audio`, `/dev/dsp`)** | 🟡 (`audio_alsa.c`) | 🟡 (`audio_alsa.c`) | ✅ (`audio_aq.c`) | ✅ (`audio_aq.c`) | ✅ (`audio_aq.c`) | ✅ (Wine `audio_winmm.c`) | 🟡 (`audio_winmm.c`) | ✅ (WebAudio) | `audio` (`audio_beep.c`) |
| **9. Display / Wayland (`--gui`)** | ✅ (`headless` QEMU / `display_x11` compiled) | ✅ (`headless` QEMU HVF / `display_x11` compiled) | ✅ (`display_cocoa`+headless) | ✅ (`display_cocoa`+headless) | ✅ (`display_cocoa`+headless) | 🟡 (`display_win32`+headless) | 🟡 (`display_win32`+headless) | ✅ (`?gui=` Canvas) | `live-darwin-gui` / `live-linux-*-qemu` |
| **10. Network (`--egress` / `-p`)** | 🟡 (Linux `L` ✅) | 🟡 (compiled) | ✅ (直连/代理) | ✅ (直连/代理) | ✅ | 🟡 (Wine `N` ✅) | 🟡 | ⚠️ (Wisp TCP+DNS, 无通用 UDP) | `tests/net/run.sh` / `wisp` |
| **11. GDB/LLDB (`--debug gdb=`)** | 🟡 (Linux `L` ✅) | 🟡 (`aarch64_shadow` compiled) | ✅ (`shadow` RSP) | ✅ (HW single-step) | ✅ (`rosetta` RSP) | 🟡 (`x86_shadow` compiled) | 🟡 (`aarch64_shadow` compiled) | ❌ | `live-darwin-gdb` / `tests/vdebug` |
| **12. `run -d` / `vmia exec [-i] [-t]`** | ✅ (`exec -t`/`-it` QEMU 6.12) | ✅ (`exec -t`/`-it` QEMU HVF 6.12) | ✅ (`run -d`+`ps`+`exec -t/-it`+`stop`) | ✅ | ✅ | 🟡 (Wine 仅测) | 🟡 | ❌ (单实例) | `live-darwin-detach-exec` / `live-linux-*-qemu` |
| **13. 默认镜像自动拉取 (`vmia shell` / `import`)** | ✅ (`core/fetch`) | ✅ (`core/fetch`) | ✅ | ✅ | ✅ | ✅ (Wine `import`→`ELFROOT3` ✅) | 🟡 (`ELFROOT3` compiled) | ❌ (外部传 pack) | `win32-x64(wine) import->pack` |

---

## 2. 存量不对齐清单（按优先级排序）

### P0 — 已全部完成对齐 ✅
1. **测试矩阵基线格对齐**：`darwin-arm64 (shadow/hv)`、`darwin-rosetta`、`wasm32 (node)`、`linux-x86_64` 统一接入 `smoke` + `fork+exec` + `threads`。
2. **macOS 补齐 `--root *.pack`（`imagefs`）**：经 broker 传递 pack fd（兼容 App Sandbox）、支持 tmpfs overlay 与 `:ro`，`shadow`/`hv`/`rosetta` 全部实测通过。
3. **macOS `vmia run -d` / `ps` / `exec` / `stop` 与 Rosetta `snapshot`/`restore`**：均已实测通过并接入 `moon.yml` 与 `tests/matrix/run.sh`。

### P1 — 跨平台功能对齐（进行中）
4. **全平台 `--gui`（Wayland 合成器 + 宿主显示后端）— 已统一接入 ✅（Linux/Win 原生宿主待实测）**：
   - 共用 `display/wayland.c` + `display/wayland_kernel.c` + `display/display_headless.c`，各宿主接入原生后端：macOS `display_cocoa.m`、Linux `display_x11.c`（`dlopen libX11.so.6`）、Windows `display_win32.c`（动态 `user32.dll`+`gdi32.dll`）、WASM `display_wasm.c`。
   - 6 平台全部 `-Werror` 编译通过，macOS（`shadow` / `hv` / `rosetta`）均已通过 `wl_window` 实测（`240x160 pixel=0xff2060c0`）。
5. **Windows `vmia shell` / `vmia import` 自动拉取与解包 — 已完成 ✅**：
   - 在 `host/win32/state_dir.c` 实现 `instance_tree_*`，直接把 tar 归档（含符号链接、硬链接、权限）原子写入 `ELFROOT3` rootfs pack，无需 Windows 管理员/开发者模式权限；`win32-x64` 与 `win32-arm64` 均 `-Werror` 编过，且在 CrossOver Wine 下实测 `vmia.exe import alpine-3.21.3-x86_64.tar.gz` 产出 `7.5M` `ELFROOT3` 包并可直接启动 `/bin/sh`。
6. **全平台 `--debug gdb=PORT`（GDB/LLDB 远程调试）— 已统一对齐 ✅**：
   - `darwin-arm64 (shadow)`、`darwin-rosetta`、`win32-x64`、`win32-arm64`、`linux-x86_64` 均已接入 `engine/shadow/gdb_rsp.c`；本次补齐了 `darwin-arm64 (hv)` 基于 ARM64 硬件单步（`MDSCR_EL1.SS` + `SPSR_EL1.SS` + `EC=0x32`/`0x3C`）的 GDB-RSP 支持，并在 macOS 三引擎（`shadow` / `hv` / `rosetta`）上全部实测通过寄存器读取、单步与继续执行（`live-darwin-gdb`）。
7. **Linux 宿主实测 `--gpu`（EGL）与 `--audio`（ALSA/Pulse）**：
   - `gles_egl.c` 与 `audio_alsa.c` 已编译通过，需在 Linux 宿主/CI（如 Mesa llvmpipe + Pulse dummy sink）跑通实测。

### P2 — 架构级补齐
8. **`linux-aarch64` worker — 已完成并实测 ✅**：
   - 新增 `host/linux/shadow_aarch64.c`、`worker/linux_aarch64.c` 及 `build_linux.sh --arch aarch64`（`zig cc -target aarch64-linux-musl`），`host/linux/{program,syscall_filter,thread,signals}.c` 与 `engine.h` 统一支持双架构；已在 QEMU Alpine 6.12 aarch64 (HVF) 中全部通过 7 项实测（`smoke` / `fork+exec` / `threads` / `pack + :ro` / `--gui=headless-once` / `run -d`+`exec -t`/`-it` / `snapshot`+`restore`），接入 `moon run vmia:live-linux-aarch64-qemu`。
9. **N:M 调度器（`core/sched/`）**：
   - 统一解决 **WASM 多线程真并行**（COOP/COEP + Web Workers）与 **`hv_aarch64` 单 VM 多 `TTBR0_EL1` 纯硬件 `fork`**。
10. **Windows 原生宿主（非 Wine）与 Windows ARM64 实测**。

---

## 3. 统一验证入口

```sh
# 1. 快速回归（布局 + core/gles ASan 单测 + JS 语法 + 双架构 guest GLES 驱动）
moon run vmia:check-quick

# 2. 全平台 6 目标并行编译（wasm + linux-x64 + win-x64 + win-arm64 + macos-arm64 + macos-rosetta）
moon run vmia:build-all

# 3. 本机实测基线（WASM Node + macOS arm64 shadow/hv/migrate + Rosetta）
moon run vmia:live-wasm-node vmia:live-macos

# 4. 生成带时间戳和 branch@commit 的全量矩阵报告（matrix.md + matrix.json）
moon run vmia:matrix-report
```
