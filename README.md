# VMIA

**Run unmodified Linux ELF programs anywhere — Linux, macOS, Windows, iOS, browsers (WebAssembly), and 8 MiB ESP32-S3 — with no VM daemon, no container runtime, and no root.**

Freeze any live Linux process like an **Actor** and lazily resume it page-by-page over HTTP `206 Range` on another OS or inside a plain browser tab.

| **1.1×** native CPU | **4.6×** faster `fork+exec` | **~200 ms** browser boot | **1.6 MiB** RAM floor |
| :---: | :---: | :---: | :---: |
| Linux x86-64 Shadow JIT | macOS `--engine hv` vs. `/bin/sh` | Unmodified Alpine in Wasm | 64-bit Linux on ESP32-S3 |

```text
                Unmodified Linux ELF + RootFS (Alpine / Debian / ...)
                                         │
                   ┌─────────────────────▼─────────────────────┐
                   │     VMIA Core (core/) + Unified GuestAbi  │
                   │  Syscalls, M:N Sched, Signals, VFS/FUSE,  │
                   │  epoll, PTY, GPU/Audio, Portable Snapshots│
                   └─────────────────────┬─────────────────────┘
                                         │
      ┌──────────────────┬───────────────┴──────────────┬──────────────────┐
      ▼                  ▼                              ▼                  ▼
Linux / macOS / iOS  Windows x64/ARM64          WebAssembly           ESP32-S3
Shadow JIT /         Shadow JIT                 Online JIT + IR       IR Interp + Flash XIP
Apple HV (M:N)       (VEH lazy pager)           MT (SAB) / no-COOP    (8 MiB PSRAM + lwIP)
```

---

## Why VMIA?

| | Capability | What it unlocks |
| --- | --- | --- |
| **Zero-Privilege Linux** | Single user-mode binary, no Docker, no root | Instant `vmia shell` on macOS/Windows/Linux, CI containers, and locked-down sandboxes |
| **Hybrid Shadow Engine** | Shadow JIT + Apple `hv` + Wasm Online JIT + No-JIT | Best execution tier per host with one shared Linux kernel ([deep dive](docs/hybrid-shadow-engine.md)) |
| **Cross-OS Live Handoff** | Freeze & HTTP `206 Range` lazy restore | Teleport live processes (incl. PTYs) across `Linux ↔ macOS ↔ Wasm ↔ ESP32-S3` |
| **Browser & Mobile Wasm** | `vmia-mt.wasm` (multi-core) + `vmia.wasm` (no-COOP) | Full Alpine / Python / SQLite in a static page or offline single-file HTML5; V8 & iOS Safari safe |
| **AI Agent Sandbox** | `--root :ro --upper`, `--egress deny\|proxy`, snapshots | ~200 ms cold boot, locked egress, and millisecond rollback for tool-using agents |
| **GUI, GPU, Audio & GDB** | Wayland, OpenGL ES 3.0, `/dev/dsp`, GDB/LLDB RSP | Run Linux desktop/3D apps and debug ELFs from host LLDB/GDB without disabling SIP |

---

## Quick Start

> Prerequisites: Zig 0.15.2 (`pip install ziglang==0.15.2`) + Xcode Command Line Tools on macOS.

### 1. Instant Linux shell (no Docker, no VM, no root)
```sh
sh runtime/tools/build_macos.sh /tmp/vmia   # or build_linux.sh / build_windows.sh
/tmp/vmia/vmia shell                        # downloads & verifies Alpine 3.21.3 on first run
/tmp/vmia/vmia shell -- apk add tree        # packages persist in ~/.vmia
```

### 2. Freeze a live process & lazily resume it from S3 / COS
```sh
/tmp/vmia/vmia run --name app --root /tmp/alpine /bin/busybox sh -c 'while :; do date; sleep 1; done' &
/tmp/vmia/vmia snapshot --exit app /tmp/app.snap && wait
/tmp/vmia/vmia restore --lazy --root /tmp/alpine https://.../app.snap
```

### 3. Turn any Docker / OCI image into a single offline HTML5 file (`oci2html`)
```sh
python3 runtime/tools/oci2html.py alpine:3.21 -o alpine.html   # double-click file:// in Chrome/Safari
```
Or serve a multi-core browser page (`vmia-mt.wasm` + zero-COOP fallback):
```sh
ZIG=.../zig sh runtime/tools/build_web.sh /path/to/rootfs /tmp/web
node runtime/embed/web/serve.mjs /tmp/web
```

See the **[Cookbook](docs/cookbook.md)** for macOS `--engine hv`, AI agent sandboxing (`--egress`), remote GDB/LLDB debugging, Wayland `?gui=`, and ESP32-S3 QEMU recipes.

---

## Headline Benchmarks

| Environment | Workload | Result | Context |
| --- | --- | ---: | --- |
| **Linux x86-64** (`shadow`) | CPU interpreter loop / TCP RTT | **1.1×** / **1.2×** native | SQLite / Python / `git`: 2.2–2.8× native |
| **macOS M1 Max** (`--engine hv`) | `sh fork+exec ×50` | **119.8 ms** | **4.6× faster** than native macOS `/bin/sh` (553.5 ms) |
| **Wasm AArch64** (cold JIT) | TabBench `fs-walk` (9,755 × 10) | **1.54s** (**6.88×** native) | Cross-`fork+exec` AOT cache (`unkernel` 7.8×, `CheerpX` 8.9×) |
| **Wasm AArch64** (cold JIT) | TabBench `gzip` (50 MB) | **14.23s** (**8.18×** native) | `unkernel` 10.0×, `CheerpX` 3.6× |
| **Wasm AArch64** (cold JIT) | Zstd 1.6.0 (20 MB `-3`) / SQLite 50k | **3.03s** / **2.69s** | 6.6 MB/s pipe in Wasm; bit-exact vs. native |
| **Wasm x86-64** (cold JIT) | Python 3.12 (5-workload suite) | **5.44s** (`9.94s` wall) | `py-fib30` 1.70s (12.8× native); iOS WebKit safe |

Full tables, methodology, and native baselines: **[docs/benchmarks.md](docs/benchmarks.md)**.

---

## Platform Support

| Host | Guest | Status |
| --- | --- | --- |
| **Linux x86-64 / AArch64** | x86-64 / AArch64 | Reference worker: Shadow JIT, snapshots, `userfaultfd` lazy restore, FUSE, GPU/ALSA, GDB RSP |
| **macOS (Apple Silicon)** | AArch64 (`shadow` & `--engine hv`), x86-64 (Rosetta) | App Sandbox broker, Apple `hv` M:N engine, `hv ↔ shadow` & cross-OS migration, CGL/Metal, CoreAudio, Wayland, 64-bit Wine |
| **WebAssembly (Browser / Node)** | x86-64 + AArch64 (unified single `vmia.wasm`) | Auto-detects ELF `e_machine` (`x86-64` & `AArch64`) in one `vmia.wasm` / `vmia-mt.wasm`, online Wasm JIT, V8 tail calls / WebKit 10-deep fallback, WebGPU/Vulkan/WebAudio/Wayland, Wisp relay, WebRTC P2P migration |
| **iOS (Simulator / App)** | AArch64 | `VMIA.xcframework`, no-JIT threaded execution, EAGL GPU, CoreAudio, PTY *(Simulator verified; device ongoing)* |
| **ESP32-S3 (8 MiB PSRAM)** | x86-64 | Flash XIP `ELFROOT3`, lwIP sockets, COS lazy restore *(QEMU 9.2.2 verified; physical board pending)* |
| **Windows x64 / ARM64** | x86-64 / AArch64 | Shadow JIT, VEH lazy restore, WASAPI *(x64 verified under Wine; native Windows & ARM64 pending)* |

Per-feature status across all 10 `Host × ISA` targets: **[Capability Matrix](tests/matrix/CAPABILITY_MATRIX.md)** · **[Platform Baseline](tests/elf-runtime/BASELINE.md)**.

---

## Development & CI

Local development and GitHub Actions share one task graph via [moon](https://moonrepo.dev/) (`moon.yml`):

```sh
moon run vmia:check-quick            # layout + core/gles ASan unit tests + JS syntax + guest GLES
moon run vmia:build-all              # parallel cross-compile of all host targets
moon run vmia:live-wasm-mixed-node   # dual-arch Wasm E2E (Python 3.12, SQLite, Zstd, CPU/crypto)
moon run vmia:live-macos             # macOS Apple Silicon suite (shadow + hv + Rosetta + GPU/Audio/GUI/GDB)
```

Conformance & stress testing includes external Linux suites under [tests/external/](tests/external/) (gVisor syscall tests and LTP), Go runtime preemption/stress (`moon run vmia:ci-go`), LeakSanitizer CI, and dual-arch QEMU + Wasm E2E suites.

---

## Deep Dives & Documentation

- **[Hybrid Shadow Engine](docs/hybrid-shadow-engine.md)** — Shadow JIT, Apple HV, WebAssembly online JIT, and no-JIT tiers
- **[Benchmarks & Methodology](docs/benchmarks.md)** — Full Linux, macOS, and WebAssembly TabBench / mixed-workload results
- **[Cookbook & Recipes](docs/cookbook.md)** — Cross-host builds, `--engine hv`, lazy COS snapshots, AI sandboxing, GDB/LLDB, ESP32-S3
- **[CONTRIBUTING.md](CONTRIBUTING.md)** · **[AGENTS.md](AGENTS.md)** — Prerequisites, layer boundaries, and contributor rules
- **[Runtime Developer Guide](runtime/README.md)** · **[Design Docs](runtime/refactor/ARCHITECTURE.md)** *(design notes under `runtime/refactor/` are primarily in Chinese)*
- **[Known Defects](runtime/refactor/90-known-defects.md)** · **[Open TODOs](runtime/refactor/TODO.md)**

---

## Security & License

See [SECURITY.md](SECURITY.md) for the trust model and vulnerability reporting.
VMIA is licensed under the [MIT License](LICENSE). Third-party vendored libraries and external test suites are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
