# VMIA

**One user-mode Linux kernel, one snapshot format: run unmodified Linux ELF programs on Linux, macOS, Windows, iOS, browsers (WebAssembly), and 8 MiB ESP32-S3 — freeze any live process into a snapshot and lazily resume it across operating systems or inside a plain browser tab, with no container runtime and no root.**

VMIA translates guest machine code through its **[Hybrid Shadow Engine](docs/hybrid-shadow-engine.md)** (native Shadow JIT, Apple `Hypervisor.framework` `--engine hv`, WebAssembly online JIT, and no-JIT IR tiers) and implements Linux's system calls itself on top of the host, so an unmodified Linux ELF, its dynamic linker, and its root file system run as an ordinary user process. Because VMIA owns the entire Linux state of the guest, a running process behaves like an **Actor**: freeze it into a snapshot at any time, store it on object storage (S3/COS), and lazily resume it page-by-page on another OS, inside a browser, or on an edge device.

- **Zero privileges, no container runtime.** Runs as an ordinary process with the invoking user's permissions — works in locked-down environments, CI containers, AI agent sandboxes, and spot instances.
- **Cross-host live handoff & lazy restore.** Snapshot a running Linux process (memory, registers, open files, `/dev/shm`, pipes, PTYs) and lazily fault pages over HTTP `206 Range` + `ETag` from S3/COS across hosts (`Linux ↔ macOS arm64 (shadow ↔ hv) ↔ macOS Rosetta ↔ WebAssembly ↔ ESP32-S3`).
- **Transparent browser multi-threading — and zero-COOP fallback.** `build_web.sh` emits both `vmia-mt.wasm` (multi-Worker M:N scheduler over `SharedArrayBuffer`) and `vmia.wasm` (single-threaded cooperative async): pages with `COOP`/`COEP` headers automatically run multi-core Linux (`nproc > 1`), while plain static pages or `<iframe>`s transparently fall back to `vmia.wasm` with zero errors. `build_html.py` can also bundle an entire Alpine Linux + Wisp networking environment into a single offline HTML5 file (`file://`).
- **All-host GPU, Audio & Wayland GUI.** Bare-syscall OpenGL ES 3.0 (`--gpu`, backed by EGL/CGL/Metal/EAGL/WebGPU/WebGL2), `/dev/dsp` PCM audio (`--audio`, ALSA/CoreAudio/WASAPI/WebAudio), and an integrated Wayland compositor (`--gui`).
- **macOS Apple Silicon native speed (`--engine hv`).** In addition to the default App Sandbox `shadow` binary translator (with a persistent rootfs broker channel), `--engine hv` runs unmodified Linux AArch64 binaries natively on Apple `Hypervisor.framework` with a preemptive M:N vCPU scheduler, in-process `fork`/`execve` (**4.6× faster than native macOS `/bin/sh` on `fork+exec`**), GPU, audio, GDB RSP, and bidirectional live migration with `shadow`.
- **Scales down to 8 MiB PSRAM (ESP32-S3).** A shared no-MMU layer and compact kernel tables shrink the instance footprint to 1.6 MiB, running unmodified x86-64 Alpine binaries from Flash XIP with lwIP networking and COS lazy snapshot restore *(verified on QEMU 9.2.2 ESP32-S3; physical board pending)*.
- **Real Linux interfaces & tooling.** Guest-side FUSE without host FUSE, `epoll`, `AF_UNIX` with FD passing, `/proc`, POSIX locks, `--egress` traffic/DNS control, `--serial` passthrough, and host-side remote GDB/LLDB debugging (`--debug gdb=PORT`).

```text
  Unmodified Linux ELF + RootFS (Alpine / Debian / ...)
                         │
            ┌────────────▼────────────┐
            │   VMIA Core (core/)     │  Tasks, M:N Sched, Signals, VFS/FUSE,
            │   100% Host-Agnostic    │  epoll, AF_UNIX, PTY, GPU/Audio, Snapshots
            └────────────┬────────────┘
                         │
   ┌─────────────────────┼───────────────────────┬──────────────────┐
   ▼                     ▼                       ▼                  ▼
Linux / macOS / iOS  Windows x64/ARM64    WebAssembly           ESP32-S3
Shadow JIT /         Shadow JIT           vmia-mt.wasm (M:N) /  IR Interp + Flash XIP
Apple HV (M:N)       (VEH lazy pager)     vmia.wasm (no-COOP)   (8 MiB PSRAM + lwIP)
```

## What you can build with VMIA

- **Zero-Docker Linux CLI across desktop OSes**: Run unmodified Alpine/Debian ELF binaries (and 64-bit Wine on macOS Rosetta) with read-only `.pack` roots, copy-on-write `--upper` overlays, host directory mounts (`-v`), port forwarding (`-p`), and serial passthrough (`--serial`) — no hypervisor daemon or root required.
- **Zero-backend Linux in the browser & mobile WebView**: Run Alpine Linux, Python 3.12, SQLite, Zstd, or custom CLI tools inside a static web page or a single offline HTML5 file (`build_html.py`), with optional TCP/DNS egress over a Wisp relay (`Node` / Cloudflare Worker) and verified compatibility across Chrome/V8 and iOS Safari/WebKit.
- **Cross-OS live handoff & spot-instance migration**: Freeze a live Linux process into a portable snapshot and lazily resume it on another OS, across cloud providers, or inside a browser tab — ideal for resumable compute, instant rollback, and stateful edge handoff.
- **AI agent & tool-use sandbox**: Boot a fresh Linux environment in ~200 ms with a read-only rootfs, ephemeral scratch overlay, locked network egress (`--egress deny` or proxy), and millisecond snapshot/restore for safe experimentation.
- **Linux GUI, GPU & Audio without a VM**: Run unmodified Wayland apps with OpenGL ES 3.0 (`--gpu`) and PCM audio (`--audio`) rendered natively on macOS Cocoa, browser WebGPU/WebGL2 Canvas (`?gui=`), or iOS Simulator.
- **Unprivileged binary debugging & tracing**: Attach host `gdb` or `lldb` (`--debug gdb=PORT`) and inspect categorized syscalls (`--trace=fs,net,mem,proc,sig,sync`) without root or disabling macOS SIP.

## Quick start

Prerequisites: Zig 0.15.2 (`pip install ziglang==0.15.2`, or `ZIG=/path/to/zig`), plus Xcode Command Line Tools on macOS.

```sh
# Linux x86-64 (static musl)
sh runtime/tools/build_linux.sh /tmp/vmia

# macOS Apple Silicon (arm64 shadow + hv)
sh runtime/tools/build_macos.sh /tmp/vmia

# macOS Rosetta (x86-64)
sh runtime/tools/build_macos_rosetta.sh /tmp/vmia-x64

# Windows x64 / ARM64 (cross-compiled with zig)
sh runtime/tools/build_windows.sh /tmp/vmia-win64
sh runtime/tools/build_windows.sh --arch aarch64 /tmp/vmia-win-arm64
```

### 1. Instant Linux shell — no Docker, no VM, no root
```sh
/tmp/vmia/vmia shell                    # downloads & verifies Alpine 3.21.3 on first run
/tmp/vmia/vmia shell -- apk add tree    # packages persist in ~/.vmia
/tmp/vmia/vmia shell tree --version
```
*(Offline? Run `/tmp/vmia/vmia import /tmp/alpine.tar.gz` first.)*

### 2. Choose execution engine on macOS Apple Silicon (`shadow` vs `hv`)
```sh
# Default (App Sandbox + shadow binary translator)
/tmp/vmia/vmia run --root /tmp/alpine /bin/busybox uname -a

# Apple Hypervisor.framework (preemptive M:N vCPU pool + in-process fork)
/tmp/vmia/vmia run --engine hv --root /tmp/alpine /bin/busybox sh -c 'nproc && ls / | wc -l'
```

### 3. Freeze a running process & teleport it over HTTP / S3 / COS
```sh
/tmp/vmia/vmia run --name app --root /tmp/alpine /bin/busybox sh -c \
  'i=0; while :; do i=$((i+1)); [ $((i % 2000000)) = 0 ] && echo tick $i; done' &
sleep 3
/tmp/vmia/vmia snapshot --exit app /tmp/app.snap && wait
/tmp/vmia/vmia restore --lazy --root /tmp/alpine /tmp/app.snap          # local lazy restore
/tmp/vmia/vmia restore --lazy --root /tmp/alpine https://.../app.snap   # direct HTTP 206 Range restore
```

### 4. Browser WebAssembly (auto `vmia-mt.wasm` multi-core + zero-COOP fallback)
```sh
ZIG=.../zig sh runtime/tools/build_web.sh /path/to/rootfs /tmp/web
node runtime/embed/web/serve.mjs /tmp/web                    # COOP/COEP -> auto vmia-mt.wasm (multi-core)
node runtime/embed/web/serve.mjs /tmp/web --no-isolation     # plain HTTP -> auto vmia.wasm fallback
```
Or bundle everything into a single self-contained offline HTML5 file (`file://`):
```sh
python3 runtime/tools/build_html.py /tmp/web /tmp/vmia-alpine.html
```

### 5. Jail an AI agent or script with read-only root & locked egress
```sh
/tmp/vmia/vmia run --root /tmp/alpine:ro --upper /tmp/scratch \
  --egress deny -v /path/to/workspace:/work -w /work /bin/sh
```
Swap `--egress deny` for `--egress socks5://127.0.0.1:1080` or `http://...` to route all guest TCP & DNS through a proxy.

### 6. Debug a guest Linux binary from host GDB / LLDB
```sh
/tmp/vmia/vmia run --debug gdb=1234 --root /tmp/alpine /bin/busybox ls
# In another terminal:
lldb -o "gdb-remote 127.0.0.1:1234"          # or: gdb -ex "target remote 127.0.0.1:1234"
```

### 7. Resume a 64-bit Linux snapshot on an 8 MiB PSRAM ESP32-S3
Build [runtime/embed/esp32/](runtime/embed/esp32/) with ESP-IDF v5.3+ (`idf.py set-target esp32s3 && idf.py build`), pack Alpine into Flash XIP (`ELFROOT3`), and boot in QEMU 9.2.2 (`-machine esp32s3 -m 8M -nic user,model=open_eth`): the firmware lazily restores a snapshot over COS in ~100 ms and can immediately `fork + exec + wget` via lwIP.

## Development & CI (unified `moon` workflow)

Local development and GitHub Actions CI run the exact same task graph via [moon](https://moonrepo.dev/) (`moon.yml`):

```sh
curl -fsSL https://moonrepo.dev/install/moon.sh | bash -s -- 2.6.8

moon run vmia:check-quick        # layout + core/gles ASan unit tests + JS syntax + dual-arch guest GLES
moon run vmia:build-all          # parallel cross-compile of all host targets (incl. vmia-mt.wasm)
moon run vmia:live-wasm-node     # vmia.wasm (x86-64) in Node (smoke + fork+exec + threads + migrate)
moon run vmia:live-wasm-aarch64-node # vmia-aarch64.wasm in Node (smoke + fork+exec + threads + migrate)
moon run vmia:live-wasm-mt-node  # vmia-mt.wasm in Node worker_threads (nproc>1 + fork+exec + 4-thread M:N)
moon run vmia:live-wasm-mixed-node # dual-arch Wasm E2E (Python 3.12, SQLite, Zstd, CPU/crypto)
moon run vmia:live-macos         # full macOS Apple Silicon suite (shadow + hv + Rosetta + GPU/Audio/GUI/GDB/migrate)
moon run vmia:ci-linux           # exact GitHub Actions Linux CI suite
moon run vmia:ci-macos           # exact GitHub Actions macOS CI suite
```

**Conformance & stress testing:** In addition to unit tests (ASan/TSan) and LeakSanitizer CI, VMIA tracks compatibility against external Linux conformance suites under [tests/external/](tests/external/) (gVisor syscall tests and LTP syscall regressions), Go runtime preemption/stress tests (`moon run vmia:ci-go`), and dual-arch QEMU + WebAssembly end-to-end suites.

## Where it stands

| Host | Guest | State |
| --- | --- | --- |
| **Linux x86-64 / AArch64** | Linux x86-64 / AArch64 | Reference worker: Shadow JIT, snapshots, `userfaultfd` lazy restore, FUSE, GPU/ALSA, GDB server, LeakSanitizer CI |
| **macOS (Apple Silicon)** | Linux AArch64 (`shadow` & `--engine hv`); x86-64 via Rosetta | Persistent rootfs broker (App Sandbox), native Apple `Hypervisor.framework` M:N engine (`--engine hv`), `hv ↔ shadow` & cross-OS migration, CGL/Metal GPU, CoreAudio, Wayland GUI, GDB RSP, rootfs packs |
| **WebAssembly (Browser / Node)** | Linux x86-64 / AArch64 | `vmia.wasm` / `vmia-aarch64.wasm` + `vmia-mt.wasm` (multi-Worker M:N over `SharedArrayBuffer`), online Wasm JIT + offline AOT, cross-module `table 0` dispatch (tail calls on V8/Firefox, 10-deep non-tail fallback on WebKit/iOS Safari), single-file HTML5 bundle (`VMIAHTML1`), WebGPU/WebGL2, WebAudio, xterm.js, Wayland desktop, Wisp relay |
| **iOS (Simulator / App)** | Linux AArch64 | Static library (`libvmia_ios.a`), threaded no-JIT execution, EAGL GPU, CoreAudio, PTY, rootfs pack *(verified on iOS Simulator; physical device testing ongoing)* |
| **ESP32-S3 (8 MiB PSRAM)** | Linux x86-64 | Flash XIP `ELFROOT3` rootfs, lwIP BSD sockets, COS lazy restore *(verified on QEMU 9.2.2 ESP32-S3; physical board pending)* |
| **Windows x64 / ARM64** | Linux x86-64 / AArch64 | Shadow JIT, VEH lazy restore, WASAPI audio *(x64 verified under Wine/CrossOver; native Windows & ARM64 hardware verification pending)* |

The [capability matrix](tests/matrix/CAPABILITY_MATRIX.md) and [platform baseline](tests/elf-runtime/BASELINE.md) track per-capability results by host.

## Performance

### Linux x86-64 (Shadow JIT vs native)
Median of 10 interleaved runs on a 4-CPU Linux host ([full report](tests/perf/results/f457797-linux-x86_64.md) · [benchmark guide](tests/perf/README.md)):

| Case | VMIA, × native |
| --- | ---: |
| CPU: interpreter loop (`cpu.interp`) | 1.1× |
| TCP round trip | 1.2× |
| CPU: recursive calls (`cpu.fib`) | 1.7× |
| System call (`sys.getpid`) | 2.2× |
| SQLite / Python / `git` workloads | 2.2–2.8× |
| Compile a C project | 4.6× |

### macOS Apple Silicon (M1 Max, Alpine aarch64)
- `shadow` (App Sandbox, persistent broker channel) `stat_20k`: **1,790 ms** (39.4× faster than per-call `SCM_RIGHTS` broker)
- `--engine hv` (M:N hardware vCPUs) `stat_20k`: **1,603 ms**
- `--engine hv` `sh fork+exec ×50`: **119.8 ms** (**4.6× faster than native macOS `/bin/sh` at 553.5 ms**)

### WebAssembly (Apple M1 Max, Node.js, cold-start online JIT)
Single cold-start runs with unmodified Alpine 3.21 ELF binaries (no warmup, includes online Wasm JIT compilation; all outputs bit-exact against native):

| Workload | VMIA AArch64-Wasm | VMIA x86-64-Wasm | Notes |
| --- | ---: | ---: | --- |
| Cold boot (`/bin/true`, 100 MB pack) | **0.20s** | **0.21s** | No Linux kernel boot |
| TabBench `fs-walk` (`find` 9,755 × 10) | **1.54s** (**6.88×** native) | **2.83s** | Cross-`fork+exec` AOT cache (`unkernel` 7.8×, `CheerpX` 8.9×) |
| TabBench `gzip` (50 MB) | **14.23s** (**8.18×** native) | **14.20s** user | `unkernel` 10.0×, `CheerpX` 3.6× |
| TabBench `sha256sum` (50 MB) | **1.18s** (~4× SW native) | **1.17s** user | `unkernel` 4.1×, `CheerpX` 3.9× |
| TabBench `sort` (40 MB, 1.16M lines) | **34.21s** user (35.27s real) | — | 57.8M guest blocks/s (`unkernel` 11.3×, `CheerpX` 4.6×) |
| TabBench `shell-loop` (100k) | **6.69s** (~19–22× BusyBox) | — | 99.98% AOT coverage (`unkernel` 22.3×, `CheerpX` 5.3×) |
| Pure compute: `sha256-8M` / `vm-20M` | **1.31×** / **0.43×** native | **1.39×** / **1.15×** native | 28 hot regs in Wasm locals |
| Zstd 1.6.0 (20 MB `-3` pipe) | **3.03s** real | **4.69s** real | 6.6 MB/s compress+decompress in Wasm |
| SQLite 3.48 (50k rows + index + join) | **2.69s** real | **2.83s** real | 300k rows steady-state: 14.77s / 15.79s user |
| Python 3.12 (5-workload suite) | — | **5.44s** (`9.94s` wall) | `py-fib30` 1.70s (12.8× native); WebKit 10-deep fallback: 8.91s |

*(TabBench reference ratios for `unkernel` and `CheerpX` are from [leaningtech/tabbench](https://github.com/leaningtech/tabbench) on Intel Core Ultra 7 268V / Chrome with warmup; compare ratios to native rather than absolute seconds.)*

## Documentation

- **[Hybrid Shadow Engine technical overview](docs/hybrid-shadow-engine.md)**: how Shadow JIT, Apple HV, WebAssembly online JIT, and no-JIT tiers share one Linux core
- [CONTRIBUTING.md](CONTRIBUTING.md): prerequisites, verification loop, and contribution rules
- [AGENTS.md](AGENTS.md): architecture layout rules, checks, and coding-agent guide
- [Runtime developer guide](runtime/README.md) · [Architecture](runtime/refactor/ARCHITECTURE.md) *(design notes under `runtime/refactor/` are primarily in Chinese)*
- [Snapshots](runtime/refactor/11-snapshot.md) · [Cross-host lazy snapshots & COS](runtime/refactor/43-lazy-snapshot-cos.md)
- [WebAssembly worker](runtime/refactor/34-wasm.md) · [AOT](runtime/refactor/39-aot.md) · [Wisp networking](runtime/refactor/40-wisp.md)
- [Wayland display](runtime/refactor/40-display.md) · [GPU](runtime/refactor/41-gpu.md) · [Remote GDB/LLDB](runtime/refactor/40-vdebug.md) · [FUSE](runtime/refactor/12-fuse.md)
- [Known defects](runtime/refactor/90-known-defects.md) · [Open TODOs](runtime/refactor/TODO.md)

## Security & License

See [SECURITY.md](SECURITY.md) for the trust model and vulnerability reporting.
VMIA is licensed under the [MIT License](LICENSE). Third-party vendored libraries and external test suites are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
