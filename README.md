# VMIA

**One user-mode Linux kernel, one snapshot format: freeze a live Linux process on macOS or Linux and lazily resume it over HTTP Range in a no-COOP browser tab, on another OS, or on an 8 MiB ESP32-S3 — no hypervisor, no container runtime, no root.**

VMIA translates a guest's machine code and implements Linux's system calls itself on top of the host, so an unmodified Linux ELF, its dynamic linker, and its root file system run as an ordinary user process. Because VMIA owns the entire Linux state of the guest, a running process behaves like an **Actor**: freeze it into a snapshot at any time, store it on object storage (S3/COS), and lazily resume it page-by-page on another OS, inside a plain web page, or on an edge device.

- **Zero hypervisor, zero privileges.** Runs as an ordinary process with the invoking user's permissions — works in locked-down environments, CI containers, AI agent sandboxes, and spot instances.
- **Cross-host live handoff & lazy restore.** Snapshot a running Linux process (memory, registers, open files, `/dev/shm`, pipes, PTYs) and lazily fault pages over HTTP `206 Range` + `ETag` from S3/COS across hosts (`macOS Rosetta ↔ COS ↔ WebAssembly ↔ ESP32-S3`).
- **Runs in any browser — even without COOP/COEP.** `vmia.wasm` runs an Alpine shell or Wayland desktop in a browser with optional Wasm AOT compilation and Wisp networking. Cooperative async lazy paging (`INSTANCE_STEP_WAIT`, `vmia.snapshotSourceAsync`) streams snapshots over plain `fetch(Range)` with **no `SharedArrayBuffer` or COOP/COEP headers** required.
- **Scales down to 8 MiB PSRAM (ESP32-S3).** A shared no-MMU layer and compact kernel tables shrink the instance footprint to 1.6 MiB, running unmodified x86-64 Alpine binaries from Flash XIP with lwIP networking and COS lazy snapshot restore *(verified on QEMU 9.2.2 ESP32-S3; physical board pending)*.
- **Close to native where it matters.** Same-arch Shadow JIT runs CPU-bound code at 1.1–2× native and system calls at ~2× native (benchmarks below).
- **Real Linux interfaces & tooling.** Guest-side FUSE without host FUSE, `epoll`, `AF_UNIX` with FD passing, `/proc`, POSIX locks, `--egress` traffic/DNS control, `--serial` passthrough, and host-side remote GDB/LLDB debugging (`--debug gdb=PORT`).

```text
  Unmodified Linux ELF + RootFS (Alpine / Debian / ...)
                         │
            ┌────────────▼────────────┐
            │   VMIA Core (core/)     │  Tasks, Signals, VFS/FUSE, epoll,
            │   100% Host-Agnostic    │  Loopback/AF_UNIX, PTY, Lazy Snapshots
            └────────────┬────────────┘
                         │
    ┌────────────────────┼────────────────────┬──────────────────┐
    ▼                    ▼                    ▼                  ▼
Linux / macOS       Windows x64/ARM64    WebAssembly         ESP32-S3
Shadow JIT          Shadow JIT           IR Interp + AOT     IR Interp + Flash XIP
(x86-64 / ARM64)    (VEH lazy pager)     (No-SAB async COS)  (8 MiB PSRAM + lwIP)
```

## How to play

Build once on x86-64 Linux (needs zig 0.15.2 via `pip install ziglang==0.15.2`, or Alpine's `cc` / `musl-gcc`; takes ~20s):

```sh
sh runtime/tools/build_linux.sh /tmp/vmia
```

### 1. Instant Linux shell — no Docker, no VM, no root
```sh
/tmp/vmia/vmia shell                    # downloads & verifies Alpine 3.21.3 on first run
/tmp/vmia/vmia shell -- apk add tree    # packages persist in ~/.vmia
/tmp/vmia/vmia shell tree --version
```
*(Offline? Run `/tmp/vmia/vmia import /tmp/alpine.tar.gz` first.)*

### 2. Freeze a running process & teleport it over HTTP / S3 / COS
```sh
/tmp/vmia/vmia run --name app --root /tmp/alpine /bin/busybox sh -c \
  'i=0; while :; do i=$((i+1)); [ $((i % 2000000)) = 0 ] && echo tick $i; done' &
sleep 3
/tmp/vmia/vmia snapshot --exit app /tmp/app.snap && wait
/tmp/vmia/vmia restore --lazy --root /tmp/alpine /tmp/app.snap          # local lazy restore
/tmp/vmia/vmia restore --lazy --root /tmp/alpine https://.../app.snap   # direct HTTP 206 Range restore
```

### 3. Turn any Linux rootfs (even with Wine / GUI apps) into a static Wasm web app — no COOP/COEP
```sh
ZIG=.../zig sh runtime/tools/build_web.sh /path/to/rootfs /tmp/web
node runtime/embed/web/serve.mjs /tmp/web    # http://127.0.0.1:8080/ (?gui=COMMAND for Wayland desktop)
```
`build_web.sh` packs your rootfs (CLI tools, Go/Python apps, or a Wine + Windows app rootfs) with `vmia.wasm` into plain static files that run on any static host or `<iframe>` — **no `COOP`/`COEP` headers or `SharedArrayBuffer` required**. Pair it with `vmia.snapshotSourceAsync(size, async (off, len) => ...)` in [runtime/embed/js/vmia.mjs](runtime/embed/js/vmia.mjs) to stream snapshots lazily over plain `fetch(Range)`.

### 4. Jail an AI agent or script with read-only root & locked egress
```sh
/tmp/vmia/vmia run --root /tmp/alpine:ro --upper /tmp/scratch \
  --egress deny -v /path/to/workspace:/work -w /work /bin/sh
```
Swap `--egress deny` for `--egress socks5://127.0.0.1:1080` or `http://...` to route all guest TCP & DNS through a proxy.

### 5. Debug a guest Linux binary from your host GDB / LLDB
```sh
/tmp/vmia/vmia run --debug gdb=1234 --root /tmp/alpine /bin/busybox ls
# In another terminal:
lldb -o "gdb-remote 127.0.0.1:1234"          # or: gdb -ex "target remote 127.0.0.1:1234"
```

### 6. Resume a 64-bit Linux snapshot on an 8 MiB PSRAM ESP32-S3
Build [runtime/embed/esp32/](runtime/embed/esp32/) with ESP-IDF v5.3+ (`idf.py set-target esp32s3 && idf.py build`), pack Alpine into Flash XIP (`ELFROOT3`), and boot in QEMU 9.2.2 (`-machine esp32s3 -m 8M -nic user,model=open_eth`): the firmware lazily restores a Mac Rosetta snapshot over COS in ~100 ms and can immediately `fork + exec + wget` via lwIP.

Packaged builds for [macOS](#finder-app-on-apple-silicon-macos), [Windows](#standalone-alpine-on-windows-x86-64) and [Linux](#standalone-alpine-on-linux) are described below. Contributors and coding agents should start with [AGENTS.md](AGENTS.md).

## Where it stands

| Host | Guest | State |
| --- | --- | --- |
| **Linux x86-64** | Linux x86-64 | Reference worker: Shadow JIT, snapshots, `userfaultfd` lazy restore, FUSE, GDB server, benchmark suite |
| **macOS (Apple Silicon)** | Linux AArch64; x86-64 via Rosetta | Shell, `apk`, Wayland GUI, audio, `.app` bundle, Rosetta 47-bit lazy COS restore (`SIGBUS` + `vm_remap`) |
| **WebAssembly (Browser / Node)** | Linux x86-64 | IR interpreter + Wasm AOT (47-bit dual-band), xterm.js shell & Wayland desktop, Wisp relay networking, multi-process `SNAPSHOT_SESSION` & **zero-SAB cooperative async lazy restore** *(tested in Node v24 & headless Chromium; Safari/iOS WebView verification pending)* |
| **ESP32-S3 (8 MiB PSRAM)** | Linux x86-64 | Flash XIP `ELFROOT3` rootfs, lwIP BSD sockets (UDP DNS + TCP HTTP), COS lazy restore (`101 ms` restore, `fork+exec+wget` post-restore) *(verified on QEMU 9.2.2 ESP32-S3; physical board Wi-Fi/UART pending)* |
| **Windows x64** | Linux x86-64 | Single-file Alpine with persistent home/packages & VEH lazy restore *(regression results so far from Wine/CrossOver; native Windows pending)* |
| **Windows ARM64 / iOS** | Linux AArch64 | Compiles cleanly; not yet run on hardware |

The [platform baseline](tests/elf-runtime/BASELINE.md) lists per-capability results by host. Android host is not implemented.

## Performance

Ratios to native on one x86-64 Linux host, median of 10 interleaved runs; lower is better. The host was a shared 4-CPU container, and the report marks most cells as noisy. [Full report with the machine, noise and every case](tests/perf/results/f457797-linux-x86_64.md) · [how to rerun it](tests/perf/README.md)

| Case | VMIA, × native |
| --- | ---: |
| CPU: recursive calls (`cpu.fib`) | 1.7× |
| CPU: interpreter loop (`cpu.interp`) | 1.1× |
| System call (`sys.getpid`) | 2.2× |
| Start a dynamically linked program | 3.7× |
| TCP round trip | 1.2× |
| SQLite workload | 2.2× |
| Python workload | 2.4× |
| `git` workload | 2.8× |
| Compile a C project | 4.6× |

Process creation is the weak spot: `fork` costs about 10× native and `fork`+`exec` about 21×, which shell-heavy workloads feel. A four-way parallel compile did not finish within the suite's time limit in this run.

## Roadmap

- **Hardware & OS verification:** physical ESP32-S3 board (Wi-Fi STA + UART interactive shell), native Windows x64/ARM64, Safari/iOS WebView, and iOS device (threaded tier).
- **Compatibility suites:** expand coverage against `gVisor` Linux syscall tests, `pjdfstest`, `libuv`, and Go runtime tests.
- **Cross-host migration:** Hot Bundle heat-sorting on Rosetta/Linux snapshots, multi-process `SNAPSHOT_SESSION` freeze on Darwin/Linux, reference-chained incremental snapshots, and post-copy live migration.
- **Desktop & packaging:** Wayland popup/subsurface/multi-DPI polish, dual-arch `.vmia` app bundles, and GPU buffer sharing.

## Documentation

- [AGENTS.md](AGENTS.md): build, run, and change the runtime
- [Runtime build guide](runtime/README.md) and [architecture](runtime/refactor/ARCHITECTURE.md)
- [Cross-host lazy snapshots & COS architecture](runtime/refactor/43-lazy-snapshot-cos.md) · [Snapshots](runtime/refactor/11-snapshot.md)
- [WebAssembly worker](runtime/refactor/34-wasm.md) · [AOT](runtime/refactor/39-aot.md) · [Wisp networking](runtime/refactor/40-wisp.md)
- [Wayland display](runtime/refactor/40-display.md) · [Remote GDB/LLDB](runtime/refactor/40-vdebug.md) · [FUSE](runtime/refactor/12-fuse.md) · [Egress](runtime/refactor/10-network.md)
- [ELF regression suite](tests/elf-runtime/README.md) · [Known defects](runtime/refactor/90-known-defects.md) · [Open TODOs](runtime/refactor/TODO.md)

The packaged desktop builds and Linux checkpoint workflows below use the compatibility runtime under `runtime/legacy/`.

## Finder app on Apple Silicon macOS

Build a locally signed application bundle from an Alpine ARM64 rootfs that contains Thunar, a font, and keyboard data.

```sh
sh runtime/legacy/build_macos_app.sh work/VMIA.app alpine-desktop.tar
open work/VMIA.app
```

The second argument can also be a prepared rootfs directory. Double-clicking the app opens the Linux file manager at `/root` in a macOS window. The launcher and sandboxed worker run from `Contents/Helpers`. The signed Alpine rootfs is served read-only from `Contents/Resources/Alpine`. The app neither downloads nor expands the runtime or rootfs at startup. Guest files in `/root` are writable and persist in `~/.vmia/desktop/home` or in the corresponding directory under `VMIA_HOME`.

Run `python3 tests/gui/e2e/macos_app.py work/VMIA.app` from a logged-in Mac desktop to verify signing, the Launch Services entry point, and persistence across two launches.

### Desktop audio on macOS

Prepare the Alpine rootfs with `apk add pulseaudio pulseaudio-utils pulseaudio-alsa` before building the app. The builder includes the audio service in the signed bundle. PulseAudio clients use the instance's audio socket automatically. macOS asks for microphone access when a guest application starts recording.

Run `VMIA.app/Contents/MacOS/vmia audio devices` on the Mac to list its Core Audio inputs and outputs. Each direction follows the macOS default. For a running instance, pass its control socket to `vmia audio --instance SOCKET` with `select output ID`, `detach all`, or `attach all`. During a detach, the PulseAudio streams remain open, playback is discarded, and recording receives silence.

## Desktop shell on Apple Silicon macOS

Build the standalone `vmia` executable with `sh runtime/legacy/build_standalone_macos.sh dist/vmia-desktop`. Run `./dist/vmia-desktop` to open the default Alpine login shell. VMIA uses an existing ARM64 `alpine` image when available and downloads the Alpine minirootfs on first use otherwise.

```sh
./dist/vmia-desktop
# In the Alpine shell:
apk add tree
tree --version
```

The guest starts in `/root`. Home files and packages live in separate persistent directories under `~/.vmia/desktop`, or under `$VMIA_HOME/desktop` when set. `apk` runs with guest root identity using the current macOS user's privileges. Run `./dist/vmia-desktop shell tree --version` to invoke the installed tool from macOS. For a compatible graphical application installed in the same environment, use `./dist/vmia-desktop shell --gui APPLICATION`.

The desktop shell has a controlling terminal and supports `fg` and `Ctrl+C`. Keyboard suspension with `Ctrl+Z` is pending.

On macOS, BusyBox `top` lists the live guest processes in its VMIA instance. CPU time comes from the host's worker counters and the CPU summary uses the host's logical CPU count as capacity. `VSZ` counts guest mappings. `/proc/<pid>/status` reports the worker's measured `VmRSS`, and the memory summary adds those resident sets. The displayed free memory is host RAM capacity minus that sum.

Use `sh tests/legacy/elf-runtime/desktop.sh ./dist/vmia-desktop` to verify first launch, package installation, persistence, `top`, and interactive terminal behavior with temporary VMIA state. The test uses Python 3 and downloads Alpine and the `tree` package.

### Record runtime performance

On Apple Silicon, prefix a foreground `shell`, `run`, or `exec` invocation with `vmia perf -o TRACE.jsonl`. The trace file is created separately from guest output. A GUI recording includes Wayland resize and Cocoa presentation events.

```sh
./dist/vmia-desktop perf -o vmia-perf.jsonl shell --gui APPLICATION
python3 runtime/legacy/perf/report.py vmia-perf.jsonl
python3 runtime/legacy/perf/report.py vmia-perf.jsonl --pid PID --tid TID --serial SERIAL
```

See [VMIA perf measurements](runtime/legacy/README.md#vmia-perf) for the event clock and measurement boundaries.

## Standalone Alpine on Windows x86-64

Build with Zig, Python 3, and an unpacked Alpine x86-64 minirootfs on a host with a POSIX shell.

```sh
sh runtime/legacy/windows/build_x86_64_shadow.sh work/windows-desktop --alpine-rootfs /path/to/alpine-x86_64
```

Copy `vmia.exe` to Windows. Run it without arguments to start Alpine's shell, or invoke a bundled program directly.

```powershell
.\vmia.exe
.\vmia.exe shell top -b -n 1
.\vmia.exe shell cat /etc/alpine-release
```

The executable contains an uncompressed, read-only Alpine rootfs. The launcher starts a worker from the same executable path. The worker uses the current Windows user's permissions and reads Alpine directly from the PE section. First launch requires no download, executable copy, or unpacking.

The shell starts in `/root`. Files there persist under `%LOCALAPPDATA%\VMIA\home`. Run `apk add tree` inside the shell to install the Alpine package. Its files and the package database persist under `%LOCALAPPDATA%\VMIA\packages`. Set `VMIA_HOME` to place both state directories elsewhere. After closing and reopening VMIA, run `tree --version` or `apk info -e tree` to check the installation.

The shell supports pipelines such as `ls | wc -l`. Child workers start from the same executable path and pass guest memory through an anonymous Windows mapping. BusyBox `top` lists processes in the current desktop session.

## Instance SOCKS5 egress

Set `VMIA_PROXY` at launch to route outbound TCP and DNS over HTTPS through the same SOCKS5 proxy. Use a numeric proxy address and an explicit port. The proxy must accept unauthenticated SOCKS5 connections.

```sh
VMIA_PROXY=socks5h://127.0.0.1:1080 ./vmia shell apk update
```

On Windows PowerShell, set `$env:VMIA_PROXY = 'socks5h://127.0.0.1:1080'` before running `./vmia.exe shell apk update`.

The guest resolver uses UDP or TCP at `127.0.0.53:53`. Both transports share an in-memory cache for that VMIA instance. Cached replies expire by TTL and `SERVFAIL` is never cached. VMIA sends cache misses as certificate-verified HTTPS requests to `https://1.1.1.1/dns-query`. The instance denies direct DNS on ports 53 and 853 and denies non-loopback UDP. Loopback connections stay local. If the proxy is unavailable, unexpired cached answers can still be used, DNS cache misses return `SERVFAIL`, and outbound TCP fails. There is no fallback to direct connections or the host resolver.

For a private DoH resolver or interoperability testing, set `VMIA_DOH_URL` to a numeric HTTPS URL and optionally set `VMIA_DOH_CA_FILE` to a trusted PEM CA file on the host. The proxy itself must already be reachable using the configured IP address.

When `VMIA_PROXY` is unset, `VMIA_DNS_PROXY` remains available for DNS-only routing through an HTTP CONNECT or SOCKS5 proxy.

The macOS build uses the system libcurl. On Linux, build with `VMIA_DOH=1` and a target static libcurl and dependencies available through `pkg-config --static`. For the Windows desktop template, use `--curl-prefix` and `--openssl-prefix` with target static libcurl built against OpenSSL and target static OpenSSL. DNS runs inside the VMIA distribution on all three platforms.

## Set the guest timezone

Set `VMIA_TZ` before launching a guest session. VMIA passes the value to guest programs as `TZ`. Named zones such as `Asia/Shanghai` require `tzdata` in the guest rootfs. You can install it once with `apk add tzdata`.

```sh
VMIA_TZ=Asia/Shanghai ./vmia shell date '+%Z %z'
```

On Windows PowerShell, set `$env:VMIA_TZ = 'Asia/Shanghai'` before running `./vmia.exe shell date '+%Z %z'`. The setting applies to the session and the programs it starts.

## Standalone Alpine on Linux

The Linux launcher is one static ELF per architecture, with an uncompressed Alpine archive appended to it. VMIA's shared ELF loader loads the program and its interpreter from the mapped archive. Guest file access goes through the shared VFS and descriptor table. Startup runs as an ordinary user with Linux seccomp syscall dispatch and requires neither rootfs extraction nor filesystem mounts or namespaces. This runtime is for trusted packages.

```sh
./vmia shell sh -ec 'echo hello > memo.txt; apk add tree'
./vmia shell sh -ec 'cat memo.txt; apk info -e tree; tree /root'
```

The shell starts in `/root`. VMIA stores home files and package changes in `home` and `packages` under `$XDG_DATA_HOME/vmia` or `~/.local/share/vmia`. Set `VMIA_HOME` to choose a separate state directory. VMIA creates these directories on demand and reads unmodified files from the embedded archive. `apk` sees guest root identity, and host file writes use the launching user's permissions. Persistent path resolution uses Linux `openat2`, available since Linux 5.6. VMIA records removals of archived entries under `whiteouts` so a deleted file stays hidden across launches and in directory listings.

Build a native template with `sh runtime/legacy/linux/build.sh work/vmia-template`. To cross-build it, set `ZIG` to a Zig executable and pass `aarch64` or `x86_64` as the second argument.

### Local session checkpoint

On the same Linux host, the session supervisor saves the guest process tree on receipt of `SIGUSR2`. Send it to the PID of the `checkpoint --session` command once the application is running. The guest needs no checkpoint syscall. A successful save exits the source workers. A failed save reports an error on stderr and lets the source session continue.

```sh
./vmia checkpoint --session session.snapshot -- /bin/app &
supervisor=$!
# Once the application is ready, request its checkpoint and wait for the save.
kill -USR2 "$supervisor"
wait "$supervisor"
./vmia restore --session session.snapshot
./vmia restore --session --eager session.snapshot
```

The session format supports private anonymous memory, shared memfd mappings, internal pipes, verified read-only files in the persistent layer and explicitly rebound standard streams. The current format faults private pages in from the local snapshot by default. Keep the snapshot contents unchanged while workers use its mappings. Each shared memfd is copied once into a backing object before guest execution. Pending internal pipe reads and futex waits are rebuilt before guest execution, including futex bitsets and absolute deadlines within the same host boot. Other blocking syscalls need to finish before the freeze deadline. Snapshots on noexec mounts and restores with the eager option copy all private pages before resuming. Older Linux snapshot formats must be recreated. [Linux session checkpoint regression and benchmark](tests/legacy/elf-runtime/README.md#linux-本地会话快照)

### Restore a session from a local S3 server

Build the Linux template with `VMIA_S3=1` and static libcurl with SigV4 support. Save a session snapshot with the bundled executable and upload the file to a local S3-compatible server. Set `VMIA_S3_ENDPOINT`, `AWS_ACCESS_KEY_ID` and `AWS_SECRET_ACCESS_KEY` for the host process. The signing region defaults to `us-east-1`; `AWS_REGION`, `AWS_DEFAULT_REGION` and `AWS_SESSION_TOKEN` are supported.

```sh
VMIA_S3=1 sh runtime/legacy/linux/build.sh work/vmia-template
VMIA_S3_ENDPOINT=http://127.0.0.1:9000 ./vmia restore --session --pager=userfaultfd s3://bucket/session.snapshot
```

Use the original bundled executable and `VMIA_HOME` on the same Linux host. S3 restore requires explicitly selecting a pager. The `userfaultfd` option needs a descriptor that handles kernel-originated faults, such as access to `/dev/userfaultfd`. Local restore defaults to mapping the snapshot file. S3 restore reads object metadata and rebuilds shared resources before releasing workers. Private pages come from conditional Range requests using the original ETag. A failed page fetch stops the restored worker group.

### Local single-thread checkpoint

A Linux ELF can cooperate by issuing `VMIA_LINUX_CHECKPOINT_SYSCALL` from [`checkpoint_abi.h`](runtime/legacy/linux/checkpoint_abi.h). The armed worker saves to a new local file and exits. The same bundle and `VMIA_HOME` can restore it in a new worker, where the syscall returns zero and execution resumes at the instruction after the trap.

```sh
./vmia checkpoint guest.snapshot -- /bin/my-program
./vmia restore guest.snapshot
./vmia restore --eager guest.snapshot
```

The format supports private anonymous mappings, including the loaded ELF, stack and heap, and rebinds the three standard descriptor slots to the new worker's streams. Saving requires a single process with no other open descriptors, custom signal dispositions or guest-created temporary filesystem state. Restore reserves the original addresses, then lets Linux fault in pages from private mappings of the local snapshot. The file is created with mode `0600`. Keep its contents unchanged while a worker is using it. `--eager` and snapshots on `noexec` mounts use the full-copy restore path.

On Linux with a musl toolchain, `python3 tests/legacy/elf-runtime/linux_checkpoint.py work/vmia-template` verifies both restore modes. `python3 tests/legacy/elf-runtime/linux_checkpoint_bench.py work/vmia-template` compares them on a 1 GiB heap with a 64-page working set. It measures from launching a fresh worker to reading the first output, then samples snapshot file-cache residency and guest heap page-table residency while the worker waits for input.

`python3 tests/legacy/elf-runtime/linux_checkpoint_sqlite.py work/vmia-template /path/to/sqlite-amalgamation-3540100` runs the same restore comparison with the SQLite 3.54.1 CLI. It builds from the official amalgamation, saves a 250,000-row in-memory database via a test SQL function, and times the first verified response to a primary-key lookup or a table scan sent over stdin. The cold run evicts and checks the snapshot's Linux file page cache before starting each worker. [SQLite source archive](https://sqlite.org/2026/sqlite-amalgamation-3540100.zip)

## Compile or replace a rootfs payload

`vmia compile` combines a VMIA template and an uncompressed rootfs. The command is available on Linux, macOS, and Windows. A Linux or Windows template chooses the output format and architecture. On macOS, specify the Linux or Windows template explicitly.

```sh
tar --format=ustar -C alpine-rootfs -cf alpine.tar .
./vmia-template compile --rootfs alpine.tar -o ./vmia
./vmia compile --rootfs alpine-new.tar -o ./vmia-next
./vmia compile --rootfs ./vmia-next -o ./vmia-rebuilt
```

The output must be a new file. Each rebuild replaces the previous appended payload. The source executable and its persistent state stay available independently of the output. Compiling uses the rootfs you supply. Installed packages in a running environment live in its state directory.

Use the same architecture-matched tar to target Windows x86-64. The compiler converts it to the Windows rootfs pack at compile time. Build a blank Windows template with `sh runtime/legacy/windows/build_x86_64_shadow.sh work/windows --desktop-template`. For example, from macOS or Linux run:

```sh
./vmia compile --template work/windows/vmia-template.exe --rootfs alpine-x86_64.tar -o ./vmia.exe
```

- [Runtime build and execution](runtime/README.md)
- [ELF regression suite and application workloads](tests/elf-runtime/README.md)
- [AArch64 trace compilation and recovery](runtime/legacy/TRACE_COMPILATION.md)
- [Performance investigation and parallel tasks](runtime/PERFORMANCE_HANDOFF.md)
