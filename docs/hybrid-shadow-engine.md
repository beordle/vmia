# The VMIA Hybrid Shadow Engine

VMIA runs unmodified Linux ELF binaries across radically different host environments — from native Linux and Apple Silicon to locked-down macOS App Sandboxes, Windows, iOS, web browsers (WebAssembly), and 8 MiB PSRAM microcontrollers — without rewriting Linux semantics per host.

The core architectural choice that makes this possible is the **Hybrid Shadow Engine**: guest code is never executed directly inside the host's own address-space assumptions. Instead, **one host-agnostic Linux kernel (`runtime/core/`)** and **one unified guest address space (`GuestAbi`)** sit above multiple interchangeable execution tiers — native shadow binary translation, hardware-assisted `Hypervisor.framework` execution, WebAssembly online JIT, and no-JIT IR interpretation.

```text
                Unmodified Linux ELF (x86-64 / AArch64)
                                  │
           ┌──────────────────────▼──────────────────────┐
           │   VMIA Core (runtime/core/) + GuestAbi      │
           │   Unified address arena, syscalls, signals, │
           │   VFS/FUSE, PTY, epoll, portable snapshots  │
           └──────────────────────┬──────────────────────┘
                                  │
     ┌────────────────┬───────────┴───────────┬──────────────────┐
     ▼                ▼                       ▼                  ▼
  Tier 1           Tier 2                  Tier 3             Tier 4
  Shadow JIT       Apple HV (--engine hv)  Wasm Online JIT    No-JIT / Compact
  (Linux, macOS,   (macOS Apple Silicon)   (Browser / Node)   (iOS / ESP32-S3)
   Windows)        Preemptive M:N vCPU     IR -> Wasm modules Threaded / IR
  Shadow banks +   Per-proc TTBR0_EL1      table 0 dispatch   Zero RWX pages
  write-watches    Shadow <-> HV migrate   MT (SAB) / ST      1.6 MiB RAM floor
```

---

## 1. Why "Shadow" and Why "Hybrid"?

Traditional user-mode Linux compatibility layers hit two hard walls:

1. **Host-policy walls:** macOS App Sandbox, iOS, Windows AppContainer, and web browsers restrict or forbid raw `syscall` interception, `ptrace`/`seccomp`, arbitrary `mmap` addresses, or RWX JIT pages.
2. **Portability walls:** Execution engines that leak host memory layout or host-specific thread/signal state into the guest cannot snapshot a live process on one OS and resume it on another.

VMIA solves both by keeping **guest code as ordinary data** in a deterministic `GuestAbi` arena and selecting the fastest execution tier the current host permits:

| Tier | Implementation | Hosts | Guest ISA | Key Strength |
| --- | --- | --- | --- | --- |
| **Shadow JIT** | [`runtime/engine/shadow/`](../runtime/engine/shadow/) | Linux, macOS (`shadow` / Rosetta), Windows | x86-64, AArch64 | 1.1×–2.0× native on CPU-bound code on Linux x86-64 ([report](../tests/perf/results/f457797-linux-x86_64.md)), App Sandbox safe, no root or hypervisor |
| **Hardware HV** | [`runtime/host/darwin/hv_aarch64.c`](../runtime/host/darwin/hv_aarch64.c) | macOS Apple Silicon (`--engine hv`) | AArch64 | Native hardware speed, M:N vCPU pool, in-VM `fork` |
| **Wasm Online JIT** | [`runtime/arch/ir/wasm.c`](../runtime/arch/ir/wasm.c), [`runtime/worker/wasm_aot_rt.c`](../runtime/worker/wasm_aot_rt.c) | Browsers (Chrome, Safari/iOS, Firefox), Node.js | x86-64, AArch64 | Runs unmodified Linux in Web Workers; ~200 ms cold boot; zero backend |
| **No-JIT / IR** | [`runtime/arch/ir/ir_interp.c`](../runtime/arch/ir/ir_interp.c), [`runtime/worker/ios_aarch64.c`](../runtime/worker/ios_aarch64.c) | iOS (no-JIT), ESP32-S3 (8 MiB PSRAM) | AArch64, x86-64 | Zero JIT/RWX requirement; fits in 1.6 MiB RAM with Flash XIP |

Because every tier operates on the **exact same `core/` task state and `GuestAbi` layout**, tiers are not isolated silos — a process can freeze on one tier and resume on another.

---

## 2. Tier 1: Native Shadow Binary Translation (`runtime/engine/shadow/`)

On desktop and server hosts without `--engine hv`, VMIA runs guests through its shadow engines ([`x86_64.c`](../runtime/engine/shadow/x86_64.c) and [`aarch64.c`](../runtime/engine/shadow/aarch64.c)).

- **Guest code is data; execution lives in shadow banks.** Guest executable pages are mapped non-executable on the host. Basic blocks and super-blocks are translated into isolated shadow code banks ([`code_space.c`](../runtime/engine/shadow/code_space.c)) with direct block chaining and inline syscall trampolines.
- **Self-modifying code & guest JITs (V8, Go, LuaJIT, Python).** Whenever a guest page is translated, VMIA arms a write-watch ([`watch.c`](../runtime/engine/shadow/watch.c)). Writes to translated code pages — including writes through a separate writable alias of a shared `mmap` ([`share.c`](../runtime/engine/shadow/share.c)) — trap and invalidate only the affected translations.
- **Deterministic CPU baselines.** By default, VMIA exposes a named CPU feature baseline (e.g., `x86-64-v3-crypto`) rather than raw host `CPUID`, ensuring translated code and saved CPU state remain portable across machines (`--cpu host` is opt-in).
- **Persistent translation cache.** Verified translations can be persisted and shared across runs ([`share_aot.c`](../runtime/engine/shadow/share_aot.c), [`share_cache.c`](../runtime/engine/shadow/share_cache.c)) to cut repeat startup latency.
- **Host-agnostic callback boundary.** The shadow engines never include host OS headers; memory mapping, code publication, trap handling, and thread primitives are injected through callback tables so Linux, macOS, and Windows share the same translation core.

---

## 3. Tier 2: Apple Silicon Hardware Hybrid (`--engine hv`)

On macOS Apple Silicon, passing `--engine hv` activates [`runtime/host/darwin/hv_aarch64.c`](../runtime/host/darwin/hv_aarch64.c), backed by Apple's unprivileged `Hypervisor.framework`:

- **Preemptive M:N vCPU scheduler.** Guest threads are multiplexed onto a pool of hardware `hv_vcpu_t` instances with timer-driven preemption and hardware single-step support for GDB/LLDB (`--debug gdb=PORT`).
- **In-process `fork` via per-process `TTBR0_EL1`.** Rather than spawning a new macOS host process per Linux `fork`, each guest process receives its own stage-1 page table inside the same VM. Combined with copy-on-write page tracking, a guest `fork` needs no new host process. (No measurement of it is committed yet: [benchmarks](benchmarks.md) publishes only figures with a raw report.)
- **Bidirectional `shadow ↔ hv` live migration.** Because `hv` and `shadow` share the exact same AArch64 `GuestAbi` arena (`[0x8000000000, 0x8200000000)`) and `core/` kernel structures, a running process (including live `core/tty` PTYs) can snapshot under `shadow` and restore under `hv`, or migrate directly to/from Linux AArch64.

---

## 4. Tier 3: WebAssembly Online-JIT & IR Engine

WebAssembly has no raw writable executable memory, so VMIA's browser/Node worker ([`wasm_x86_64.c`](../runtime/worker/wasm_x86_64.c) + [`wasm_dual_a64.c`](../runtime/worker/wasm_dual_a64.c)) unifies **both x86-64 and AArch64 guest execution inside a single `vmia.wasm`** (inspecting ELF `e_machine` on initial load and `execve`) and pairs a shared dual-arch IR with an online Wasm JIT:

```text
Guest x86-64 / AArch64 machine code
   │
   ▼  Frontends (runtime/arch/{x86_64,aarch64}/)
VMIA SSA-like IR (runtime/arch/ir/ir_ops.h)
   │
   ├──► Cold path: IR Interpreter (ir_interp.c)
   │
   └──► Hot path: Optimizer (opt.c) -> Wasm Emitter (wasm.c)
                  -> WebAssembly.Module (compiled by V8 / JSC / SpiderMonkey)
```

Key mechanisms behind its steady-state performance:

- **28 hot guest registers in Wasm locals + 2-way software TLB.** Frequently accessed architectural registers stay pinned in Wasm locals across loops, and a 2-way 4 KiB software TLB handles guest virtual-to-linear-memory translation inline before falling back to C.
- **Cross-`fork+exec` AOT cache.** Read-only rootfs binaries (such as `/bin/busybox`) are cached globally across `execve` boundaries in [`wasm_aot_rt.c`](../runtime/worker/wasm_aot_rt.c), eliminating redundant recompilation on shell-heavy workloads (`fs-walk` 10× runs at **6.88× native**).
- **Cross-module `table 0` indirect dispatch (V8 + WebKit dual-path).** Compiled Wasm modules register their block entrypoints in a shared `funcref` table (`table 0`) so indirect branches and cross-library calls (`busybox ↔ ld-musl`, CPython dispatch) stay inside Wasm without returning to C:
  - On V8 (Chrome/Node) and Firefox, VMIA emits native Wasm tail calls (`return_call_indirect`) for unbounded cross-module chaining.
  - On WebKit / iOS Safari (where cross-instance `return_call_indirect` triggers a JSC pinned-register crash at depth ≥ 2), VMIA automatically switches to a **10-deep bounded non-tail `call_indirect`** fallback that returns cleanly to C when depth hits 10 — zero crashes on real iOS devices while cutting C boundary exits by >11×.
- **Zero-exit try-fast syscalls ([`wasm_fast_path.c`](../runtime/worker/wasm_fast_path.c)).** High-frequency, non-blocking syscalls (clock/metadata queries, uncontended `futex` checks, ready I/O) complete directly inside the hot path and fall back with zero side effects if blocking or rescheduling is needed.
- **Transparent multi-threading.** `vmia-mt.wasm` runs an M:N scheduler across Web Workers over `SharedArrayBuffer` when `COOP`/`COEP` is present, and falls back seamlessly to single-threaded `vmia.wasm` on plain static hosting or `<iframe>`s.

---

## 5. Tier 4: No-JIT & Constrained Hosts (iOS & ESP32-S3)

- **iOS (`libvmia_ios.a` / `VMIA.xcframework`).** Shares the Darwin host layer (`runtime/host/darwin/`) with macOS, selecting capabilities at runtime via `host_abilities.h` rather than compile-time `#if` forks, and runs without JIT/RWX pages *(verified on iOS Simulator; physical device testing ongoing)*.
- **ESP32-S3 (8 MiB PSRAM).** Reuses the same `core/` Linux kernel with compact kernel tables (1.6 MiB instance footprint), Flash XIP `ELFROOT3` rootfs, lwIP BSD sockets, and the IR interpreter — capable of lazily restoring a 64-bit x86-64 Linux snapshot over HTTP/COS *(verified on QEMU 9.2.2 ESP32-S3; physical board pending)*.

---

## 6. Unified Invariants Across Every Tier

1. **Single `GuestAbi` address space:** `x86-64` guests always run in `[16 TiB, 80 TiB)` and `aarch64` guests always run in `[0x8000000000, 0x8200000000)` across Linux, macOS, Windows, and Wasm (`--debug core-layout`).
2. **Portable live snapshots & lazy restore:** Every tier serializes and restores the same `core/` state format, supporting local snapshots, HTTP `206 Range` + `ETag` lazy page faulting from S3/COS, and `VMIAPC01` post-copy migration.
3. **Built-in remote debugging:** [`gdb_rsp.c`](../runtime/engine/shadow/gdb_rsp.c) and `hv_aarch64.c` expose a standard GDB/LLDB Remote Serial Protocol server (`--debug gdb=PORT`) entirely in user mode — no root and no disabling macOS SIP.

---

## Further Reading

- [Architecture overview](../runtime/refactor/ARCHITECTURE.md) *(Chinese)*
- [Execution engines design](../runtime/refactor/01-engines.md) *(Chinese)*
- [Snapshots & cross-host migration](../runtime/refactor/11-snapshot.md) · [Lazy snapshots & COS](../runtime/refactor/43-lazy-snapshot-cos.md) *(Chinese)*
- [WebAssembly worker](../runtime/refactor/34-wasm.md) · [Wasm AOT & Safari compatibility](../runtime/refactor/39-aot.md) *(Chinese)*
- [Cross-platform capability matrix](../tests/matrix/CAPABILITY_MATRIX.md)
