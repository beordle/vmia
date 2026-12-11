# VMIA Cross-Platform Capability Matrix (`arm64 / amd64 × Linux / macOS / iOS / Windows / WASM`)

This matrix is the cross-platform capability baseline for VMIA. Each row tracks a unified capability across `Host × Guest ISA`, strictly distinguishing between **verified live**, **compiled only**, **partial / degraded**, and **not implemented**, and maps each row to its automated `moon.yml` verification task.

Legend:
- `✅` Implemented and verified live on the target host (or QEMU / iOS Simulator / Wine where noted)
- `🟡` Implemented and cross-compiled/linked cleanly, but not yet verified live on the native target host (`compiled only`)
- `⚠️` Partial support or degraded path (see notes)
- `❌` Not implemented

---

## 1. Platform Capability Matrix

| Capability | Linux amd64 | Linux arm64 | macOS arm64 (`shadow`) | macOS arm64 (`hv`) | macOS Rosetta (`amd64`) | iOS arm64 (`threaded`) | Windows x64 (`amd64`) | Windows arm64 (`arm64`) | WASM (`amd64`) | WASM (`arm64`) | Verification Task (`moon.yml`) |
| --- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | --- |
| **1. Build & Link (`-Werror`)** | ✅ (`build_linux.sh`) | ✅ (`--arch aarch64`) | ✅ (`build_macos.sh`) | ✅ (`build_macos.sh` + `hv.plist`) | ✅ (`build_macos_rosetta.sh`) | ✅ (`build_ios.sh --xcframework`) | ✅ (`build_windows.sh`) | 🟡 (`--arch aarch64`) | ✅ (`vmia.wasm` unified) | ✅ (`vmia.wasm` unified) | `moon run vmia:build-all vmia:build-ios-xcframework` |
| **2. Smoke (`busybox` ELF)** | ✅ (QEMU 6.12) | ✅ (QEMU HVF 6.12) | ✅ | ✅ | ✅ | ✅ (iOS Sim no-JIT; device 🟡) | 🟡 (Wine `S` ✅) | 🟡 | ✅ (Node/Browser) | ✅ (Node/Browser) | `live-linux-*-qemu` / `live-macos` / `live-ios-sim` / `live-wasm*-node` |
| **3. `fork` + `pipe` + `execve`** | ✅ (QEMU 6.12) | ✅ (QEMU HVF 6.12) | ✅ | ✅ (multi-`TTBR0_EL1`) | ✅ | ✅ (iOS Sim in-proc) | 🟡 (Wine `S` ✅) | 🟡 | ✅ (in-proc) | ✅ (in-proc) | `fork+exec` / `live-wasm*-node` |
| **4. Threads (`pthread`/TLS/`mprotect`)** | ✅ (QEMU 6.12) | ✅ (QEMU HVF 6.12) | ✅ | ✅ (M:N `hv_vcpu` pool) | ✅ | ✅ (iOS Sim 4 threads) | 🟡 (Wine `S` ✅) | 🟡 | ✅ (`vmia-mt` M:N; `vmia` ⚠️ M:1) | ✅ (`vmia-mt` M:N; `vmia` ⚠️ M:1) | `threads` / `live-wasm*-mt-node` |
| **5. Rootfs Pack (`--root *.pack` / `:ro`)** | ✅ (QEMU 6.12) | ✅ (QEMU HVF 6.12) | ✅ | ✅ | ✅ | ✅ (iOS Sim) | 🟡 | 🟡 | ✅ | ✅ | `live-darwin-pack` / `live-linux-*-qemu` / `live-ios-sim` |
| **6. Empty Root (`--empty-root`)** | ✅ | ✅ | ✅ | ✅ | ✅ | 🟡 | 🟡 | 🟡 | ❌ | ❌ | `RunHost.empty_root` |
| **7. Local Snapshot / Restore** | ✅ (QEMU 6.12) | ✅ (QEMU HVF 6.12) | ✅ (`sh`↔`hv`) | ✅ (`hv`↔`sh`) | ✅ | ✅ (iOS Sim `vmia_ios_snapshot`) | 🟡 (Wine `M` ✅) | 🟡 | ✅ (Node `wasm-self`) | ✅ (Node `wasm-self`) | `live-darwin-migrate` / `live-ios-sim` / `live-wasm*-node` |
| **8. Cross-OS Bidirectional Live Migration** | ✅ (↔ Rosetta, incl. PTY) | ✅ (↔ macOS `sh`/`hv` / iOS, incl. PTY & `run -t`) | ✅ (↔ Linux / iOS, incl. PTY & `run -t`) | ✅ (↔ Linux / iOS, incl. PTY) | ✅ (↔ Linux / WASM, incl. PTY) | ✅ (iOS Sim ↔ macOS / Linux) | 🟡 (unified `GuestAbi` arena) | 🟡 (unified `GuestAbi` arena) | ✅ (↔ Rosetta `core-layout` / `--lazy`) | 🟡 (unified `GuestAbi` arena) | `moon run vmia:live-cross-migrate` |
| **9. GPU (`--gpu`, `capset 25`)** | ✅ (QEMU Mesa llvmpipe) | ✅ (QEMU Mesa llvmpipe) | ✅ (`gles_cgl.c`) | ✅ (`gles_cgl.c`) | ✅ (`gles_cgl.c`) | ✅ (iOS Sim `gles_eagl.c`) | ✅ (Wine `gles_wgl.c`) | 🟡 (`gles_wgl.c`) | ✅ (WebGPU/WebGL2) | ✅ (WebGPU/WebGL2) | `gl_triangle.c` |
| **10. Audio (`--audio`, `/dev/dsp`)** | ✅ (QEMU `virtio_snd` ALSA) | ✅ (QEMU `virtio_snd` ALSA) | ✅ (`audio_aq.c`) | ✅ (`audio_aq.c`) | ✅ (`audio_aq.c`) | ✅ (iOS Sim `audio_aq.c`) | ✅ (Wine `audio_winmm.c`) | 🟡 (`audio_winmm.c`) | ✅ (WebAudio) | ✅ (WebAudio) | `audio_beep.c` |
| **11. Display / Wayland (`--gui`)** | ✅ (`headless` QEMU / `display_x11` 🟡) | ✅ (`headless` QEMU / `display_x11` 🟡) | ✅ (`display_cocoa`+headless) | ✅ (`display_cocoa`+headless) | ✅ (`display_cocoa`+headless) | ✅ (iOS Sim `gui_darwin`+`display_hal`) | 🟡 (`display_win32`+headless) | 🟡 (`display_win32`+headless) | ✅ (`?gui=` Canvas) | ✅ (`?gui=` Canvas) | `wl_window.c` |
| **12. Network (`--egress` / `-p`)** | ✅ (Linux `L`) | 🟡 | ✅ (direct/proxy) | ✅ (direct/proxy) | ✅ | 🟡 (`CFNetwork`/socket) | 🟡 (Wine `N` ✅) | 🟡 | ⚠️ (Wisp TCP+DNS, no raw UDP) | ⚠️ (Wisp TCP+DNS, no raw UDP) | `tests/net/run.sh` / `wisp` |
| **13. GDB/LLDB (`--debug gdb=`)** | ✅ (QEMU `$g`/`$s`/`$c`) | ✅ (QEMU `$g`/`$s`/`$c`) | ✅ (`shadow` RSP) | ✅ (HW single-step) | ✅ (`rosetta` RSP) | ❌ | 🟡 (`x86_shadow`) | 🟡 (`aarch64_shadow`) | ❌ | ❌ | `live-darwin-gdb` / `live-linux-*-qemu` |
| **14. `run -t` / `run -d` / `exec [-i] [-t]`** | ✅ (QEMU `core/tty` + resize) | ✅ (QEMU `core/tty` + resize) | ✅ (`core/tty` + resize + `ps`/`stop`) | ✅ (`core/tty` + resize) | ✅ (`core/tty` + resize) | ✅ (`core/tty` sandbox PTY) | 🟡 (`core/tty` + Console resize) | 🟡 (`core/tty` + Console resize) | ✅ (`core/tty` + `vmia.resize`, single instance) | ✅ (`core/tty` + `vmia.resize`, single instance) | `live-darwin-detach-exec` / `live-linux-*-qemu` / `live-ios-sim` |
| **15. Image Management (`images`/`import`/`pull`/`rm`/`run <img\>`)** | ✅ (`core/fetch`+CLI) | ✅ (QEMU live) | ✅ (`live-darwin-images`) | ✅ | ✅ | 🟡 (`core/fetch` linked) | ✅ (Wine `import`→`ELFROOT3` ✅) | 🟡 (`ELFROOT3` compiled) | ❌ (external pack) | ❌ (external pack) | `live-darwin-images` / `live-linux-aarch64-qemu` |
| **16. Multi-Proc Snapshot + COS Lazy Restore + Zero-Drain + `VMIAPC01` Post-copy** | ✅ (QEMU `LX1`–`LX5`) | 🟡 | ✅ (`fixed_native` + `bg_fetch`) | ✅ (`fixed_native` + `bg_fetch`) | ✅ (`MP1`–`MP7`, `LM1`–`LM6`) | 🟡 | 🟡 (`postcopy_tcp` + `bg_fetch` compiled) | 🟡 | ✅ (`MP1`–`MP7`, `LM1`–`LM6`, no-SAB async + `?postcopy=`, ESP32 QEMU `ESP1`–`ESP2` ✅) | 🟡 | `moon run vmia:live-snapshot-matrix` |

---

## 2. Completed Cross-Platform Milestones

1. **Single Source of Truth for Guest Address Space (`GuestAbi.arena_start/end`)**:
   - Unified guest arenas: `x86-64` uses `[16 TiB, 80 TiB)` and `aarch64` uses `[0x8000000000, 0x8200000000)`. Linux (`x86_64` / `aarch64`), macOS (`shadow` / `hv` / Rosetta), Windows (`x64` / `ARM64`), and WebAssembly (`--debug core-layout`) all derive their layout from `GuestAbi` with no host-specific forks.
2. **Unified `core/tty/` Terminal Subsystem & Lossless PTY Live Migration (Zero Host `openpty()`)**:
   - Eliminated all host `openpty()` / `posix_openpt()` dependencies. Linux, macOS, Windows (with dynamic Console resize), iOS, WebAssembly, and ESP32 (UART console) all share `core/tty/`, `KERNEL_SNAPSHOT_FILE_PTY`, and `kernel_pty_attach_console()`.
   - `moon run vmia:live-cross-migrate` verifies live PTY migration across `Linux aarch64 ↔ macOS shadow/hv` (including `pty_migrate_test` and `vmia run -t`), `Linux x86_64 ↔ macOS Rosetta`, and `WASM ↔ macOS Rosetta`.
3. **Direct Kernel ALSA PCM + Mesa `llvmpipe` GPU + GDB-RSP on Linux Dual-Arch QEMU**:
   - Both `live-linux-x86_64-qemu` and `live-linux-aarch64-qemu` pass `--audio` (`audio_beep` 16,800 frames via `/dev/snd/pcmC0D0p` ioctl), `--gpu` (`build_linux.sh --dynamic` + `gles_egl.c` headless `EGL_PLATFORM_SURFACELESS_MESA` + Mesa 24.2.8 `llvmpipe`, exact pixel verification), and `--debug gdb=PORT` (`$g`/`$s`/`$c`, `$T05`, `$W00`).
4. **Apple Silicon `hv_aarch64` Hardware M:N Scheduler & Per-Process `TTBR0_EL1`**:
   - Preemptive M:N `hv_vcpu` pool with in-process `fork`, in-place `execve`, hardware single-step GDB-RSP, and bidirectional live migration across `hv ↔ shadow ↔ Linux aarch64`.
5. **Unified Dual-ISA WebAssembly Online JIT & Cross-Module `table 0` Dispatch**:
   - A single `vmia.wasm` (and `vmia-mt.wasm` over `SharedArrayBuffer`) executes both `x86-64` and `AArch64` ELF binaries automatically by inspecting `e_machine`, sharing an online Wasm JIT with cross-`fork+exec` AOT caching, 2-way 4 KiB software TLB, cross-module `return_call_indirect` on V8/Firefox, and a 10-deep bounded non-tail `call_indirect` fallback for WebKit/iOS Safari.
6. **iOS `arm64` No-JIT Static Library & `VMIA.xcframework`**:
   - Built with the Xcode SDK as a dual-slice `XCFramework` (`ios-arm64` + `ios-arm64-simulator`); verified on iOS Simulator across smoke, `fork+exec`, 4-thread `pthread`, `core/tty` PTY, CoreAudio, EAGL GLES 3.0 (exact RGBA pixel check), and Wayland.

---

## 3. Remaining Verification Gaps

- **Native Windows (non-Wine) and Windows ARM64 hardware verification** (currently verified on x64 under Wine; ARM64 is `compiled only`).
- **Physical iOS device (`ios-arm64`) verification** (currently `compiled only`; iOS Simulator is verified live).
- **Further `fork` / `fork+exec` latency optimization** on shadow engines.

---

## 4. Unified Local Verification Commands (`moon`)

```sh
# 1. Quick regression (layout + core/gles ASan unit tests + JS syntax + dual-arch guest GLES drivers)
moon run vmia:check-quick

# 2. Parallel cross-compile of all host targets (wasm/wasm-mt + linux x64/arm64 + win x64/arm64 + macos arm64/rosetta + ios)
moon run vmia:build-all

# 3. Local live suites (WASM dual-arch Node + macOS arm64 shadow/hv/migrate + Rosetta + iOS Simulator)
moon run vmia:live-wasm-node vmia:live-wasm-aarch64-node vmia:live-wasm-mixed-node vmia:live-macos vmia:live-ios-sim

# 4. Dual-arch Linux QEMU suites (virtio_snd --audio, --debug gdb=PORT, --gui, exec -t, snapshot)
moon run vmia:live-linux-x86_64-qemu vmia:live-linux-aarch64-qemu

# 5. Bidirectional cross-OS live migration (Linux aarch64 <-> macOS shadow/hv, Linux x86_64 <-> Rosetta, WASM <-> Rosetta)
moon run vmia:live-cross-migrate

# 6. Multi-process lazy snapshot / zero-drain / VMIAPC01 post-copy / Linux + ESP32 QEMU matrix
moon run vmia:live-snapshot-matrix
```
