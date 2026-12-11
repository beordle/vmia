# VMIA Benchmarks & Performance

All numbers below are from real executions of unmodified Linux ELF binaries against native baselines.

---

## 1. Linux x86-64 (Shadow JIT vs. Native)

Median of 10 interleaved runs on a 4-CPU Linux host. The raw report identifies the build as a dirty checkout of `f457797` and marks the interpreter result as noisy. [Raw report](../tests/perf/results/f457797-linux-x86_64.md) · [Benchmark harness](../tests/perf/README.md)

| Workload | VMIA elapsed time / native elapsed time |
| --- | ---: |
| CPU: interpreter loop (`cpu.interp`) | **1.14×** |
| TCP round trip | **1.2×** |
| CPU: recursive calls (`cpu.fib`) | **1.7×** |
| System call (`sys.getpid`) | **2.2×** |
| SQLite / Python / `git` workloads | **2.2–2.8×** |
| Compile a C project | **4.6×** |

---

## 2. macOS Apple Silicon (M1 Max, Alpine AArch64)

| Benchmark | Engine | Result | Notes |
| --- | --- | ---: | --- |
| `sh fork+exec ×50` | `--engine hv` (M:N `hv_vcpu` + per-proc `TTBR0_EL1`) | **119.8 ms** | **4.6× faster than native macOS `/bin/sh` (553.5 ms)** |
| `stat_20k` | `--engine hv` | **1,603 ms** | Hardware vCPU execution |
| `stat_20k` | `shadow` (App Sandbox, persistent broker) | **1,790 ms** | **39.4× faster** than per-call `SCM_RIGHTS` broker |

---

## 3. WebAssembly (Apple M1 Max, Node.js, Cold-Start Online JIT)

Single cold-start runs with unmodified Alpine 3.21 ELF binaries (no warmup, includes online Wasm JIT compilation; all outputs bit-exact against native):

| Workload | VMIA AArch64-Wasm | VMIA x86-64-Wasm | Notes |
| --- | ---: | ---: | --- |
| Cold boot (`/bin/true`, 100 MB pack) | **0.20s** | **0.21s** | Zero Linux kernel boot overhead |
| TabBench `fs-walk` (`find` 9,755 × 10) | **1.54s** (**6.88×** native) | **2.83s** | Cross-`fork+exec` AOT cache (`unkernel` 7.8×, `CheerpX` 8.9×) |
| TabBench `gzip` (50 MB) | **14.23s** (**8.18×** native) | **14.20s** user | `unkernel` 10.0×, `CheerpX` 3.6× |
| TabBench `sha256sum` (50 MB) | **1.18s** (~4× SW native) | **1.17s** user | `unkernel` 4.1×, `CheerpX` 3.9× |
| TabBench `sort` (40 MB, 1.16M lines) | **34.21s** user (35.27s real) | — | 57.8M guest blocks/s (`unkernel` 11.3×, `CheerpX` 4.6×) |
| TabBench `shell-loop` (100k) | **6.69s** (~19–22× BusyBox) | — | 99.98% AOT coverage (`unkernel` 22.3×, `CheerpX` 5.3×) |
| Pure compute: `sha256-8M` / `vm-20M` | **1.31×** / **0.43×** native | **1.39×** / **1.15×** native | 28 hot guest regs pinned in Wasm locals |
| Zstd 1.6.0 (20 MB `-3` pipe) | **3.03s** real | **4.69s** real | 6.6 MB/s compress + decompress in Wasm |
| SQLite 3.48 (50k rows + index + join) | **2.69s** real | **2.83s** real | 300k rows steady-state: 14.77s / 15.79s user |
| Python 3.12 (5-workload suite) | — | **5.44s** (`9.94s` wall) | `py-fib30` 1.70s (12.8× native); WebKit 10-deep fallback: 8.91s |

*(TabBench reference ratios for `unkernel` and `CheerpX` are from [leaningtech/tabbench](https://github.com/leaningtech/tabbench) on Intel Core Ultra 7 268V / Chrome with warmup; compare ratios to native rather than absolute seconds.)*

---

## 4. ESP32-S3 Memory Footprint

The ESP32-S3 prototype recorded an approximately **1.6 MiB** instance memory footprint with a Flash XIP root filesystem in QEMU. See the [ESP32-S3 setup](cookbook.md#7-resume-a-64-bit-linux-snapshot-on-an-8-mib-psram-esp32-s3) for the emulator configuration.

---

## Reproducing Locally

```sh
# Dual-arch Wasm E2E suite (Python 3.12, SQLite, Zstd, CPU/crypto)
moon run vmia:live-wasm-mixed-node

# Native Linux shadow JIT benchmark suite
python3 tests/perf/bench.py
```
