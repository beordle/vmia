# VMIA Benchmarks & Performance

Every number on this page comes from a raw report in [`tests/perf/results/`](../tests/perf/results/),
which records the machine, the build, the method and the noise of its run. A number without such
a report is not published here.

The [live performance matrix](https://github.com/beordle/vmia/blob/perf-data/BENCHMARKS.md), on
the `perf-data` branch, is the other side: a dozen cases every night on several machines, written
by CI (`.github/workflows/perf.yml`), the last 10 rounds of each machine kept, each round's raw
`bench.py` results beside it. It shows the trend and the spread across CPUs; this page holds the
curated numbers, each from a full committed report
([design](../runtime/refactor/55-perf-matrix.md)).

---

## 1. Linux x86-64 (Shadow JIT vs. Native)

Median ratio of 10 interleaved runs, `vmia-shadow` against native, on a 4-CPU x86-64 VM shared with
other jobs (Intel Xeon @ 2.30GHz, Ubuntu 24.04, kernel 6.18). The build is a checkout of `f457797`
with uncommitted changes, and the run was taken without `--lock`: 254 of its 280 results carry the
report's *noisy* mark. The report's "Reading this run" says which ratios hold to about ±10% (the
`cpu.*`, `app.*` and process cases below among them) and which are an order of magnitude only.
[Raw report](../tests/perf/results/f457797-linux-x86_64.md) · [Benchmark harness](../tests/perf/README.md)

| Workload | Case in the report | VMIA elapsed time / native elapsed time |
| --- | --- | ---: |
| CPU: interpreter loop | `cpu.interp` | **1.14×** |
| CPU: indirect calls | `cpu.dispatch` | **1.48×** |
| CPU: recursive calls | `cpu.fib` | **1.72×** |
| CPU: Python calls | `cpu.py-calls` | **1.95×** |
| TCP round trip | `net.tcp-latency` | **1.15×** |
| System call | `sys.getpid` | **2.15×** |
| SQLite / Python / `git` workloads | `app.sqlite`, `app.python`, `app.git` | **2.21× / 2.35× / 2.75×** |
| Compile a C project | `app.compile` | **4.63×** |
| `fork` | `proc.fork-exit-wait` | **9.86×** |
| `fork` + `exec` | `proc.fork-exec` | **21.35×** |

The report also has QEMU user mode and gVisor on the same machine in the same run, the
ahead-of-time translated configuration (`vmia-aot-warm`), startup, memory and I/O, and an analysis
of where VMIA loses most.

---

## 2. macOS Apple Silicon

No raw report is committed yet. The development suites run on an M1 Max; macOS figures will be
published here with their report in `tests/perf/results/`. The release's macOS archive is
tested on GitHub's macOS runners (VMs), which are not a place to measure speed.

---

## 3. WebAssembly

No raw report is committed yet. WebAssembly runs are slower than the native worker; figures will
be published here with their report. The browser page's time to a shell prompt is recorded in
[`runtime/refactor/39-terminals.md`](../runtime/refactor/39-terminals.md) (section 6): a few
seconds for the deployed page.

---

## 4. ESP32-S3

The ESP32-S3 prototype restores a 64-bit Linux snapshot in QEMU with 8 MiB of PSRAM; no
measurement of its footprint is committed. See the
[ESP32-S3 setup](cookbook.md#7-resume-a-64-bit-linux-snapshot-on-an-8-mib-psram-esp32-s3).

---

## Reproducing Locally

```sh
# Native Linux shadow JIT benchmark suite: a report like the one above (tests/perf/README.md)
python3 tests/perf/bench.py run --matrix full --out /tmp/perf
python3 tests/perf/bench.py report /tmp/perf/results.json

# Dual-arch Wasm end-to-end suite (Python 3.12, SQLite, Zstd, CPU/crypto): a pass/fail suite
moon run vmia:live-wasm-mixed-node
```
