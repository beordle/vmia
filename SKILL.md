---
name: vmia
description: Build, extend, test, and operate VMIA — a user-mode multi-process Linux ELF runtime across Linux, macOS, Windows, WebAssembly (browser/Node), and ESP32, featuring unified GLES3/Vulkan GPU forwarding with hot-plug live migration, binfmt_misc, WebRTC P2P Post-Copy migration, transactional R2 CAS CloudFs workspaces, and the /dev/vmia guest CLI.
---

# VMIA Agent Skill

VMIA runs unmodified Linux ELF (and Wine PE via `binfmt_misc`) programs as ordinary user processes across Linux, macOS, Windows, WebAssembly (single-threaded `vmia.wasm` and multi-threaded `vmia-mt.wasm`), and ESP32 — with no VM, no container runtime, and no root privileges.

> **Core rule**: Linux semantics live in `runtime/core/` **once**. Host backends (`runtime/host/<os>/`) supply primitives only, never Linux policy. Build everything with `-Wall -Wextra -Werror` and keep `runtime/sources.txt` + `runtime/tools/layout_rules.txt` clean.

---

## 1. Key Capabilities & Entry Points

### A. Unified GPU Forwarding (GLES 3.0 + Vulkan 1.1) & Hot-Plug Migration
- **Auto-detect by default** (`RUN_GPU_AUTO = 0`; `--gpu` forces on, `--no-gpu` / `?gpu=0` disables).
- Single `/dev/dri/renderD128` exposes both `HOST_GPU_CAPSET_GLES = 25` and `HOST_GPU_CAPSET_VULKAN = 26`:
  - **Core**: `runtime/core/gpu/virtgpu.{h,c}` (DRM `add`/`remove` uevents, `KERNEL_SNAPSHOT_FILE_GPU` retired handles across live migration, `-ENODEV` on unplug).
  - **Native hosts**: `runtime/host/vulkan/host_vk_native.{h,c}` dynamically loads `libMoltenVK.dylib` / `libvulkan.so.1` / `vulkan-1.dll` (zero SDK headers) and wraps `HostGles` in `gles_cgl.c` / `gles_egl.c` / `gles_wgl.c`.
  - **Browser WebGPU**: `runtime/host/wasm/vk.{h,c}` + `runtime/embed/web/webgpu_vk.mjs` (built-in SPIR-V Compute → WGSL translator sharing `GPUDevice` with `WebGPUGl`).
  - **Auto-mounted zero-libc guest drivers**: `runtime/core/fs/gpu_driver.{h,c}` mounts `/usr/lib/vmia/{libEGL.so.1,libGLESv2.so.2,libvulkan_vmia.so}` and `/usr/share/vulkan/icd.d/vmia_icd.json` read-only in memory without touching the rootfs.
  - **Wasm-MT GPU affinity**: `KernelSchedThread.pinned` (`kernel_sched_pin`, `core/sched/sched.{h,c}` + `worker/wasm_x86_64.c`) migrates any thread executing GPU `ioctl`/`close` onto Worker 0 (which owns WebGPU/WebGL2) while pure CPU threads continue parallelizing across helper workers; a native wasm guest thread is pinned to the worker that first ran it, whose instance holds its frames.

### B. Linux `binfmt_misc`
- `runtime/core/fs/binfmt_misc.{h,c}` auto-mounts `/proc/sys/fs/binfmt_misc` and dispatches registered magic/extension rules directly in `execve(2)` (`core/task/sys_exec.c`).
- Example (run Windows `.exe` natively via Wine without prefix):
  ```sh
  echo ':DOSWin:M::MZ::/usr/bin/wine:' > /proc/sys/fs/binfmt_misc/register
  /root/app.exe
  ```

### C. WebRTC DataChannel P2P Post-Copy Live Migration (`VMIAPC01`)
- `runtime/embed/js/webrtc_postcopy.mjs` speaks the exact `VMIAPC01` binary protocol (`core/snapshot/postcopy.{h,c}`) over `RTCDataChannel` with Trickle ICE (`/signal/:room/(offer|answer|ice-src|ice-dst)` in `serve.mjs`).
- `runtime/embed/web/worker.mjs` bridges `MessagePort` → `vmia.snapshotSourceAsync()` for sub-second browser-to-browser P2P migration.
- In production over symmetric NAT (e.g. domestic CGNAT / Safari without loopback), configure a TURN server (Cloudflare Realtime TURN or self-hosted `coturn` with `use-auth-secret` time-limited HMAC credentials).

### D. cloudfs: a directory whose state lives outside the instance
- `vmia run -v STORE:GUEST:cloudfs=SIZE` (Linux x86-64 hosts). Design, guarantees and what is not done: `runtime/refactor/63-cloudfs.md`.
- `runtime/core/fs/cloudfs/`: the interfaces (`backend.h`: write log, metadata engine, object store), the pack format and the commit protocol. `runtime/host/linux/cloudfs_mount.c` is the guest processes' side, `cloudfs_commit.c` the broker's. `http_store.c` speaks to an S3 bucket and a metadata proxy, as STORE/remote names them; `tests/linux/cloudfs_servers.py` stands in for both.
- Product design of cloud workspaces (fork, rollback, sharing), of which only the browser client exists: `runtime/refactor/46-workspace-cloudfs.md`.
- **Browser 3-tier cache & client**: `runtime/embed/web/workspace_store.mjs` (`OPFS → IndexedDB → Memory` auto-fallback for WeChat in-app browser compatibility; dirty blocks pinned against LRU eviction) + local R2/D1 simulator in `serve.mjs` (`/api/blobs/have`, `/api/blobs/:key`, `/api/ws/:id/(manifest|fork|rollback)`).

### E. Extensible Guest Control Plane (`/dev/vmia` + `/usr/bin/vmia`)
- **Kernel device**: `runtime/core/fs/vmia_ctl.{h,c}` registered as `/dev/vmia` (`10:240`) in `devfs.c`, using a plain text line protocol (`write` command → `read` `OK ...` / `ERR ...`).
- **Zero-libc static guest CLI**: `runtime/guest/ctl/vmia.c` builds a **1.8 KiB** static ELF for both `x86_64` and `aarch64` (`vmia version | status | commit | gpu | help`).
- Add new guest↔host capabilities by adding a command handler in `core/fs/vmia_ctl.c` without changing the guest binary.

---

## 2. Build, Test & Verification Commands

> On macOS, pass `VMIA_OBJECT_CACHE=off` if Homebrew `ccache` has a stale `libfmt` dylib, and set `ZIG` to Zig 0.15.2.

```sh
# Fast verification: layout rules + ASan/LSan unit-core + host-gles + JS syntax + dual-arch guest GPU libs
VMIA_OBJECT_CACHE=off ZIG=$(which zig) moon run vmia:check-quick

# Build single-threaded and multi-threaded Wasm workers + run Node live tests
VMIA_OBJECT_CACHE=off ZIG=$(which zig) moon run vmia:build-wasm vmia:build-wasm-mt vmia:live-wasm-node vmia:live-wasm-mt-node

# Build dual-arch zero-libc static guest /usr/bin/vmia (1.8 KiB each)
zig cc -target x86_64-linux-musl  -static -nostdlib -fno-builtin -O2 -s -Wall -Wextra -Werror -Iruntime runtime/guest/ctl/vmia.c -o /tmp/vmia-x86_64
zig cc -target aarch64-linux-musl -static -nostdlib -fno-builtin -O2 -s -Wall -Wextra -Werror -Iruntime runtime/guest/ctl/vmia.c -o /tmp/vmia-aarch64

# Serve local web test pages (3D + Vulkan assertions: /gpu_3d_test.html, WebRTC P2P migration: /webrtc_migrate_test.html)
node runtime/embed/web/serve.mjs <WEB_DIR> --port 8091
```

---

## 3. Rules When Modifying VMIA

1. **Layer discipline**: Check `runtime/tools/layout_rules.txt` — `core/` must never `#include` host OS headers (`standard-only`). Register every new `.c` unit in `runtime/sources.txt`.
2. **Memory safety**: Every `*_init` tested in `tests/core/` must call `*_destroy` cleanly (runs under AddressSanitizer + LeakSanitizer).
3. **Be explicit about verification scope**: Always distinguish what was executed live (e.g., Wasm in Node/Chromium, macOS arm64, ASan unit tests) vs compiled-only (e.g., Linux/Windows cross-compile or MoltenVK without local driver).
4. **No `getenv()` for settings**: Put instance configuration in `RunSpec` (`core/instance/run_spec.h`) or `--debug KEY[=VALUE]`.
