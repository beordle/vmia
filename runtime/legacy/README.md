# Linux ELF runtime

The Apple Silicon macOS worker runs AArch64 Linux code natively inside an App Sandbox. It can start freestanding static PIEs and the original BusyBox and musl from the Alpine 3.21.3 AArch64 minirootfs. The launcher holds the selected root directory and serves read-only file operations over an inherited channel. The worker receives read-only file descriptors and serialized directory listings. The signed worker uses ordinary macOS process and memory APIs.

- `core/elf.c` validates the ELF and builds a load plan in guest addresses.
- `core/linux.c` builds the guest stack and auxiliary vector and dispatches Linux AArch64 and x86-64 syscalls.
- `core/fd_table.c` owns guest descriptor numbers, close-on-exec flags and reference-counted open file descriptions. Each resource provider supplies the operation that releases its backing resource.
- `macos/` provides the launcher and rootfs broker, worker sandbox, native mapping and code publication, ARM64 trap and resume paths, and the Darwin implementation of guest file and process operations.
- `windows/` provides the Windows launcher, AppContainer worker, and x86-64 execution backend.
- `linux/` provides the native Linux launcher, seccomp syscall bridge, guest address-space mappings and local checkpoint I/O. `arch/guest_registers.h` describes guest registers. The Linux backend extracts them from the trap and installs them into a fresh worker's Linux signal frame.
- `bundle/` provides the portable payload format and compiler shared by Linux, macOS, and Windows.
- `cli/` contains the VMIA command and container lifecycle.
- `gui/` contains the host display contract in `display_hal.h`, the Wayland server and protocol XML in `wayland/`, and the macOS presentation and input backend in `cocoa/`.
- `perf/` contains the runtime performance recording and report. The Darwin collector and worker probes are in `perf/darwin/`.
- The independent [ELF runtime suite](../../tests/legacy/elf-runtime/README.md) contains the fixtures and adapters for all backends.

## macOS tray

The tray companion uses the Alpine session bus and provides the StatusNotifier watcher. Each GUI instance starts its own bus. The Cocoa frontend displays the common tray model in the menu bar and returns activation and menu actions to the guest. A left click activates the application and a right click opens its menu. Apps that request menu-only behavior open their menu on either click.

Install Alpine's `dbus` and `glib` packages into the build rootfs. Build the companion against the rootfs's Alpine release, then pass it to the app builder:

```sh
sh runtime/legacy/gui/tray/build_guest.sh work/vmia-tray alpine:3.21.3
VMIA_TRAY_HELPER="$PWD/work/vmia-tray" sh runtime/build_macos_app.sh work/VMIA.app /path/to/alpine-rootfs
```

The app builder installs the guest companion before signing. GUI startup runs it and D-Bus directly from the bundled rootfs.

## Virtual GPU lifecycle

`core/gpu_device.c` models one virtual rendering device per session. The session owner serializes device transitions and command admission. The renderer and guest graphics adapter report progress through the same interface on every host.

| Transition | Condition |
| --- | --- |
| Attached → Draining | Stop admitting commands for this generation. |
| Draining → Removing | The renderer completed or failed in-flight work and retired its callbacks for this device. The guest adapter can now mark handles lost and report device removal. |
| Removing → Absent | The guest adapter confirms that removal is committed and its device state can be captured. |
| Absent → Checkpoint held | Hold the slot empty while capturing or restoring the rest of the session. |
| Checkpoint held → Absent | Release the hold when capture ends or the restored session is ready. A renderer can then attach with a new generation. A CPU-only destination can leave the slot empty. |

The GPU checkpoint record stores the last generation as a versioned little-endian value. That preserves stale handle rejection after restore. Window, input and CPU state belong to the session checkpoint. Applications that need GPU contents after removal recover them from their own saved state.

On macOS, the VirGL adapter unpublishes the vtest socket on removal and stops the renderer. Vtest clients observe connection loss. Reattachment installs a fresh renderer and publishes its socket for the new generation. Direct presentation also receives a fresh IOSurface port, and late native frames with retired tokens are discarded. The session and its Wayland compositor stay running. This Apple backend uses the same state transitions and generation rules as future backends. Whole-session capture and restore still need a separate session coordinator.

For a planned removal, the Wayland GPU lifecycle extension lets participating clients release resources before VirGL stops. VMIA waits for their replies while the old connections can still finish. A refusal or timeout leaves that generation published again. The optional Qt 6 plugin releases the Qt Quick scene graph and EGL display, retaining the native Wayland windows and QML objects. When the replacement renderer is published, the plugin initializes EGL and exposes the original windows to resume rendering.

Unexpected backend loss moves the core slot to `GPU_DEVICE_RECOVERING`. The old generation stops accepting work immediately. After the guest releases its resources, the slot moves to `GPU_DEVICE_REATTACHING`. A failed replacement launch leaves the slot ready to retry, and a successful launch advances the generation before the guest resumes. On macOS, the bundled Mesa driver fails vtest operations and discards incomplete swaps after a disconnect. Bundles containing that driver and the Qt plugin monitor the renderer even when no control descriptor is supplied. This path restores the supported Qt Quick scene, while application-owned GPU data still follows the application's device-loss contract.

```sh
cc -std=c11 -Wall -Wextra -Werror tests/gui/gpu_device_lifecycle.c runtime/core/gpu_device.c -o /tmp/vmia-gpu-device-test
/tmp/vmia-gpu-device-test
```

### macOS local worker checkpoint

The Apple Silicon `elfrun checkpoint SNAPSHOT -- ELF [ARG...]` and `elfrun restore SNAPSHOT -- ELF` commands exercise the local checkpoint backend on a standalone, single-threaded ARM64 static PIE. The guest issues `VMIA_CHECKPOINT_SYSCALL` after reaching its save point. Restore reserves the original guest addresses inside a dedicated arena, loads the saved bytes, and rebuilds translation state in a fresh sandboxed worker. The original ELF identity is required. Standard streams bind to the new worker's streams.

`tests/legacy/elf-runtime/macos_checkpoint.py` verifies this path with `fixtures/checkpoint_macos.S` built as a static PIE with 16 KiB ELF segment alignment. The Wayland session and GPU lifecycle have their own state and currently run independently of this standalone checkpoint entry.

New snapshots align the private page payload for file-backed demand paging through `runtime/core/mm`. The standalone shadow worker uses its existing fault handler to publish data pages and retry the original instruction. The reader also accepts the previous eager snapshot format.

## VMIA perf

`vmia perf -o TRACE.jsonl {shell|run|exec} ...` creates a new JSON Lines file for a foreground ARM64 workload on macOS. For `perf exec`, use an instance started by a VMIA build with perf support. Each worker identifies its Linux TID and macOS thread ID. The collector samples host thread state and cumulative user and system CPU time at 10 ms intervals, along with process-wide fault, page-in and context-switch counts. In GUI sessions the resize serial links configure, ACK, buffer commit, IOSurface copy and Cocoa layer submission.

- `time_ns` is macOS uptime in nanoseconds. The initial `clock` record relates it to the continuous clock used for legacy GUI timing. Span events use the start of the span as their timestamp.
- The process-lock counters accumulate the elapsed time of every profiled acquisition, including short acquisitions. Detailed lock wait and hold spans start at 0.5 ms. The owner field is the thread observed when acquisition began. Acquisition elapsed time can include host scheduling delays.
- Page translation and reuse record CPU time on every measured page lookup. The direct and indirect C branch-resolution paths sample CPU time at about one call in 64 and exclude nested page-lookup CPU. The collector subtracts the per-thread CPU clock cost and uses elapsed time as an upper bound when sampled CPU cannot be estimated within it. The generated guest code and the assembly fast branch path have no separate CPU counter.
- Thread-state snapshots group on-CPU and runnable threads together. Process VM counters give context for investigation. A kernel scheduling and VM trace supplies per-thread ready time and the cause and duration of individual blocking events.

Use `runtime/legacy/perf/report.py` with `--pid`, `--tid` and either `--serial` or `--interval START_NS END_NS` to examine a specific thread and window of time. Interval totals interpolate between cumulative samples. Translate-page CPU and resolver estimates describe the profiled execution, including the cost of taking the measurements.

With `--serial`, use `--phase ack-to-buffer` to scope guest thread, lock and syscall metrics from ACK to the buffer commit of the displayed frame. The report also shows the first recorded commit for the serial, which can still contain a preview buffer.

## Host-backed Linux ABI

The runtime targets trusted Linux applications on general-purpose hosts. Linux defines the contract seen by the ELF. Share the syscall ABI, guest file descriptor semantics, and loader across platforms. Use native host resources for the implementation. On Linux, matching-architecture applications can use the kernel's ELF loader and syscalls directly, including its vDSO. The implemented compatibility workers are `macos/` and `windows/`.

gVisor provides a map of the Linux interfaces an application can observe. Its Platform handles entry and address spaces, the Sentry owns Linux task and resource state, and the Gofer supplies filesystem access. Its source separates `loader`, `syscalls`, `kernel`, `mm`, `vfs`/`fsimpl`, and `socket`. `directfs` and `hostinet` show how to narrow the emulation when host resources are suitable. [Architecture](https://gvisor.dev/docs/architecture_guide/intro/) · [Sentry source](https://github.com/google/gvisor/tree/5b3efba64e90f2845228f40020347220c527f9e8/pkg/sentry) · [Directfs](https://gvisor.dev/docs/user_guide/filesystem/#directfs) · [Host networking](https://gvisor.dev/docs/architecture_guide/networking/)

WSL 1 is the closer reference for delegation. It hosts unmodified ELFs and translates operations into Windows services wherever their semantics are compatible. Linux-specific operations are implemented by its compatibility layer. Its drivers and pico processes have access to NT kernel internals, including process creation primitives used by `fork`. A normal user-mode worker needs its own execution entry and process lifecycle adapter. [Microsoft's WSL 1 architecture](https://learn.microsoft.com/en-us/previous-versions/windows/desktop/cmdline/wsl-architectural-overview)

| Subsystem | Linux state to keep | Host to use |
| --- | --- | --- |
| Execution and memory | ELF and TLS ABI, syscall entry, Linux page protections, fixed mappings, JIT visibility | Host threads and virtual memory. Adapt page granularity and executable mappings in each worker. |
| Filesystem and FD I/O | Root and mount lookup, Linux symlinks and metadata, FD numbers, shared open descriptions and close-on-exec | Host-backed files and directories for mounted paths, with small synthetic `/proc`, `/sys` and `/dev` surfaces driven by workloads. |
| Sockets and events | Linux address and option structures, errors, descriptor lifetime and epoll semantics | Host TCP/UDP and local sockets. Integrate socket readiness with epoll, kqueue or Windows I/O alongside pipes, eventfd and timers. |
| Processes, threads and signals | `clone`, `execve`, wait status, TLS, futex keys and signal masks/delivery | Host processes, threads and wait primitives. Keep Windows `fork` semantics as a separate compatibility task. |
| Time, entropy and CPU information | Linux clock IDs, auxv, vDSO symbol versions and output layouts | Host clocks and randomness, with Linux clock semantics and CPU data limited to what the backend supports. |
| Graphics | Guest display protocol, buffer formats and synchronization | Host presentation and GPU APIs behind the display protocol used by the application. |

Writable rootfs and Linux paths, `/proc/self`, and thread lifecycle are gaps for ordinary CLI programs. Use the same Linux ELF in the native Linux reference and each compatible worker to establish observable behavior before adding backend-specific shortcuts.

### Execution, Linux semantics, and host providers

```mermaid
flowchart LR
    A["Linux ELF"] --> P["Execution backend<br/>AOT, traps, context, address space"]
    A --> N["Linux native execution and ABI reference"]
    P --> L["Linux syscall ABI<br/>arm64 / x86-64"]
    L --> K["Linux resource model<br/>tasks, FD table, open file descriptions"]
    K --> R["Host providers<br/>rootfs, pipes, sockets, clocks"]
    R --> H["Darwin / Win32"]
```

Changes to trap entry, context switching and code publication belong in the execution backend. Linux register arguments, structures and return values belong in the ABI adapter. The common resource layer owns guest identity and lifetime. A provider receives a validated request and releases its backing object when its open file description dies. gVisor's `FDTable`, `FileDescription`, and address-family providers are concrete examples of these contracts. [gVisor FD table](https://github.com/google/gvisor/blob/5b3efba64e90f2845228f40020347220c527f9e8/pkg/sentry/kernel/fd_table.go) · [gVisor file descriptions](https://github.com/google/gvisor/blob/5b3efba64e90f2845228f40020347220c527f9e8/pkg/sentry/vfs/file_description.go) · [gVisor socket providers](https://github.com/google/gvisor/blob/5b3efba64e90f2845228f40020347220c527f9e8/pkg/sentry/socket/socket.go)

The FD layer uses one `GuestFileDescription` per open. An FD slot contains a reference to it and its own `FD_CLOEXEC` bit. `dup` shares the description and with it the backing offset and status flags. A blocking operation takes a reference before releasing the worker locks. The FD slot can be reused while that operation still owns the original description. `core/file_io.c` stages buffers for native streams and TCP and validates the guest destination again after the locks are restored. The final reference removes epoll interests before closing the backing resource. [Linux close semantics](https://www.man7.org/linux/man-pages/man2/close.2.html) · [Linux epoll identity](https://www.man7.org/linux/man-pages/man7/epoll.7.html)

On macOS, opening `/proc/self/fd/N` for a memfd or a linked file opened through the rootfs broker creates a new open file description with the requested access mode, its own offset and its own status flags. The memfd broker verifies the backing inode and retains its private name until the launch or instance ends, so a descriptor received via `SCM_RIGHTS` can still be reopened after the sender closes it.

The `fd.proc-reopen` runtime test exercises these semantics with Linux syscalls. Its stream cases cover an empty send carrying rights and an ordered descriptor bundle containing a disconnected socket. Darwin sends suppress host `SIGPIPE` per call, so importing a disconnected socket can preserve the entire descriptor bundle.

### Fixed-address AArch64 ELF on macOS

The optional Unicorn backend runs low-address `ET_EXEC` images through the signed worker. The loader retains the ELF guest virtual addresses in its load plan and the initial auxiliary vector. It stores the image at a separate host address and gives the translator access to registered guest ranges. Linux `svc #0` enters the existing Linux ABI and Darwin providers. Memory protection changes invalidate translated mappings. The worker retains App Sandbox and its existing JIT entitlement.

This route supports process startup with a fixed image below 4 GiB, with an optional `ET_DYN` interpreter from the rootfs. It currently uses the worker's 16 KiB page granularity. Translated pthreads share the guest mappings and FD table. The worker switches CPU contexts under the process lock and releases the lock during blocking host I/O. Native fork children can exec a translated ELF and retain their guest descriptors and working directory. The native PIE path continues to handle its existing profiles. The opt-in build statically links the supplied ARM64 Unicorn library. [Unicorn API](https://github.com/unicorn-engine/unicorn/blob/2.1.4/include/unicorn/unicorn.h) · [Unicorn license](https://github.com/unicorn-engine/unicorn/blob/2.1.4/COPYING)

```sh
ELFRUN_UNICORN="$unicorn" sh runtime/legacy/build.sh "$build" "$rootfs"
"$build/elfrun" run --rootfs "$rootfs" /usr/local/bin/claude --version
```

The `$unicorn` directory contains `include/unicorn/unicorn.h` and `lib/libunicorn.a`. The Claude regression uses the manifest-pinned Linux ARM64 musl release 2.1.334. [Fixed-address ELF regressions](../../tests/legacy/elf-runtime/README.md#固定地址-elf-与原版-claude-code)

For multithreaded guest performance, the worker can also use the AArch64 block-budget extension built from Unicorn 2.1.4. The engine checks the scheduling budget at translated block boundaries and emits worker callbacks only for AOT entry addresses. Apply the extension in a clean Unicorn 2.1.4 checkout. [Unicorn 2.1.4](https://github.com/unicorn-engine/unicorn/tree/2.1.4)

The fixed-address worker can fold unconditional AArch64 forward branches into one translated region within an aligned 256-byte window on the same guest code page. The region shares one entry check and one budget unit. Backedges and indirect entries go through their normal checks. This mode is used when the translated worker has no AOT block callbacks. Each translated instruction records its own guest PC, and writes to the region's byte range invalidate it.

The same worker can train conditional branches from their actual unlinked exits and retranslate a dominant edge into that region. See [Adaptive trace compilation](TRACE_COMPILATION.md) for the profile, publication and exit rules.

Eligible AArch64 indirect and cross-page direct branches probe Unicorn's existing per-CPU jump cache through a shared generated dispatch routine. With 1 KiB internal pages, the hash uses aligned instruction-position bits within each page group. A hit checks the guest PC, execution mode, translation flags and tracing state before branching to the translated block. The normal lookup handles misses and BTI-capable CPUs. Code writes and address-map changes use Unicorn's existing cache invalidation.

For ordinary loads and stores in the serialized AArch64 worker, a software TLB hit performs the host access and continues. The slow path checks for a requested exit after the memory helper, using the inline access address to recover the guest instruction. Block entries still observe pending requests and consume the scheduling budget. The generated entry prologue binds the budget pointer for the current execution run and every entry commits its decrement to memory.

With this extension, the worker also registers private read-write image data, the stack, and private anonymous data for direct stores. A matching software TLB entry lets generated ARM64 code execute a host store using the cached mapping. Cross-page accesses and pages with executable permissions use the existing checked write path. Mapping changes discard the old TLB entries, and a write overlapping translated executable bytes invalidates the corresponding blocks.

Little-endian AArch64 integer `LDP/STP` with 64-bit operands can check the full 16-byte span in one software TLB probe and issue a host pair instruction. The pair tags admit reads from non-executable RAM and writes to registered private RAM. Addresses with less than 8-byte alignment, page crossings, executable pages and instrumented accesses use the original ordered element helpers. Both loads must complete before either destination register is committed.

```sh
git -C "$unicorn_src" apply "$PWD/runtime/legacy/macos/unicorn-2.1.4-block-budget.patch"
cmake -S "$unicorn_src" -B "$unicorn_build" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES=arm64 -DUNICORN_ARCH=aarch64 -DUNICORN_BUILD_TESTS=OFF \
  -DBUILD_SHARED_LIBS=OFF -DCMAKE_INSTALL_PREFIX="$unicorn"
cmake --build "$unicorn_build"
cmake --install "$unicorn_build"
```

### Experimental native rebase for static ARM64 ELF

`ELFRUN_NATIVE_REBASE=1` selects native execution for a static `ET_EXEC` on the Unicorn-enabled macOS worker. The loader slides the whole image and adjusts pointer slots described by retained static relocations or ELF constructor and destructor tables. A fault on an old linked address can resolve a guest code target or replay a supported integer load or store, including register pairs, after checking permissions across the full access. The application must follow the native worker's ARM64 register ABI. This prototype resolves individual faults through the runtime. Fixed dynamic images and AOT packs select translated execution.

### Load-time AOT for fixed ARM64 ELF

Set `ELFRUN_FIXED_AOT=1` on the launcher to enable this path in a Unicorn-enabled worker. Before guest execution, the worker searches the read-only executable mappings of the fixed image and its interpreter. It joins bounded integer loops with internal forward branches into regions of up to 1,024 instructions and publishes them in a separate `MAP_JIT` mapping. When Unicorn reaches an eligible guest PC, the worker passes the guest registers and flags to the native region and resumes Unicorn at the original exit PC.

The worker maps up to sixteen guest integer registers and twenty-four 128-bit guest vector registers per region to caller-saved host registers. The emitter preserves NZCV and supports integer AdvSIMD arithmetic, variable shifts and bitwise operations. Scalar loads and stores with immediate offsets use an invariant base, a constant pointer step or a positive register-provided stride with an invariant end pointer. The worker checks the full access span and rejects address wraparound before entry. Loops with a counter check at the header can branch out early and resume at the exact destination. Counted `DC ZVA` loops use the emulated CPU's zero-block size and the same range validation.

The worker also builds guarded regions of up to 96 instructions around compiled inner loops and bitset walks. Internal backedges stay in native code. A region can use a validated guest page to translate scalar and indexed vector loads and stores. The emitter checks the effective address and access width before each access, then uses the corresponding host page and offset. An address outside the page resumes at the original guest instruction. Basic blocks debit the running thread's scheduling budget, and an exhausted region resumes at the next guest block. Unicorn handles other instructions. Changing a source mapping invalidates overlapping compiled regions. `ELFRUN_TRACE=1` reports compilation time, region executions, zeroed bytes, invalidations, and nested-region exits. [AOT regression](../../tests/legacy/elf-runtime/README.md#固定地址-arm64-elf-的加载时-aot)

#### Offline packages and RocksDB

```sh
"$build/elfrun" aot-pack --rootfs "$rootfs" /usr/bin/program > program.aot
ELFRUN_AOT_PACK="$PWD/program.aot" "$build/elfrun" run --rootfs "$rootfs" /usr/bin/program
```

`aot-pack` compiles inside the signed worker and exits before guest execution. The package uses a versioned ARM64 format with mapping-relative offsets, exact guest instruction bytes and position-independent host text. The worker rebinds offsets to the current mappings and verifies each record and its canonical host instructions before execution. Rejected packages fall back to local compilation. The same `ELFRUN_AOT_PACK` setting works with `run --instance`.

For a persistent host cache, install the optional `rocksdict` package in a Python environment. The store indexes packages by their SHA-256 and uses the same validated worker entry point.

```sh
key=$(python3 runtime/legacy/aot_cache.py --db "$cache" import program.aot)
python3 runtime/legacy/aot_cache.py --db "$cache" export "$key" > exported.aot
python3 runtime/legacy/aot_cache.py --db "$cache" run "$key" -- \
  "$build/elfrun" run --rootfs "$rootfs" /usr/bin/program
```

Keep Unicorn-generated blocks in the current engine. The portable package contains regions compiled by this runtime's AOT compiler.

### UDP, DNS and the Claude Code installer on macOS

The network-enabled worker uses Darwin IPv4 and IPv6 UDP sockets. The Linux FD layer preserves the datagram boundary, source address and truncation semantics, and passes socket readiness to the same poll and epoll providers. Guest resolvers read the rootfs's `/etc/resolv.conf`. Use nameservers the host can reach. The live regression copies an explicit resolver configuration into a disposable rootfs.

With an Alpine 3.21.3 ARM64 rootfs containing Bash, curl, CA certificates and the matching OpenSSL debug package, enable the install-tool profiles and the existing sandbox network entitlements. The profiles also cover the Alpine zstd executable when present.

```sh
ELFRUN_BUILD_NETWORK=1 ELFRUN_ALPINE_INSTALL_TOOLS=1 ELFRUN_UNICORN="$unicorn" \
  sh runtime/legacy/build.sh "$build" "$rootfs"
"$build/elfrun" instance --rootfs "$rootfs" --home "$home" /tmp/elfrun-install.sock
```

The installation regression starts with an empty home and reaches the official installer and release endpoints through guest curl. It checks that the published ELF matches the release manifest and executes the installed launcher after an instance restart. [Installer regression](../../tests/legacy/elf-runtime/README.md#官方安装脚本端到端回归)

### macOS GUI resize tracing

Set `VMIA_RESIZE_TRACE=1` on a `vmia run --gui` command to log drag, configure, acknowledgment, buffer commit, pixel copy, and Core Animation submission events to stderr. Timestamps use the host monotonic clock in microseconds. Match configure events to frames by window ID and serial, then join copies and submissions by `commit_us`. `uncovered_pt2` measures the visible window area outside the displayed guest buffer. Layer submission marks the handoff to Core Animation.

Set `ELFRUN_TRACE_FILE_IO=1` to log Darwin file syncs and positioned reads and writes that take at least 5 ms. These entries use the host uptime clock and identify the worker process and thread. File syncs keep a reference to the open file while releasing the guest process lock during the host flush.

During a Cocoa resize gesture, the compositor probes whether the client can dispatch shell events before sending the latest pointer target. It keeps one live configure in flight and briefly spaces out requests to clients that draw slowly. The window adopts each completed frame at its logical size. Mouse-up sends the final size immediately, even with a probe or frame outstanding. The compositor releases obsolete buffers.

### macOS runtime instances

An instance supervisor owns one VFS mount table and one Unix pathname socket namespace. Each `run` sends the request and its standard streams over a local control socket restricted to the current host user. The supervisor launches a sandboxed worker and returns its exit status to that client. A fork descendant can keep using the instance after the client receives its exit status. On stop, the supervisor terminates the worker trees, waits for their lifetime channels to close and removes the socket namespace. WSL 1's LX Instance and launcher service provide a model for this ownership. [Microsoft's WSL 1 architecture](https://learn.microsoft.com/en-us/previous-versions/windows/desktop/cmdline/wsl-architectural-overview)

```sh
# Run the supervisor in one terminal with a persistent guest home.
mkdir -p "$home"
"$build/elfrun" instance --rootfs "$rootfs" --home "$home" /tmp/elfrun-example.sock

# Start guest processes and shut down the instance from another terminal.
"$build/elfrun" run --instance /tmp/elfrun-example.sock /bin/cat /etc/alpine-release
"$build/elfrun" instance-stop /tmp/elfrun-example.sock
```

The broker mounts the Alpine rootfs read-only, mounts the selected host directory at the guest's `$HOME` (`/root`) when `--home` is supplied, and creates private writable `/tmp` storage for each instance. A clean stop removes that scratch storage. A new instance pointed at the same home directory sees the installed files. Each worker keeps a directory handle for its cwd. Open directory FDs keep their identity after a rename, and relative `*at` operations use that handle. File publication uses native `fsync` and same-mount `renameat`. Cross-mount renames return Linux `EXDEV`. [Writable mount regression](../../tests/legacy/elf-runtime/README.md#可写挂载与安装回归)

Pathname `AF_UNIX` stream sockets and `socketpair` use native Darwin sockets. The broker locates pathname sockets under an instance-private host directory. `SCM_RIGHTS` transfers native-backed files, pipes, standard streams and PTY slave descriptors. It preserves the underlying open-file offset, and `MSG_CMSG_CLOEXEC` sets the recipient's guest descriptor flag. For `SO_PEERCRED`, the worker maps verified host peer UID and GID into the guest. Socketpairs report the creator's guest PID. Brokered pathname connections report PID 0 for the unmapped peer.

The supervisor serializes process, process group and session changes in a shared table. A native fork child resumes guest execution after registration. Darwin process-exit events release its group membership, reparent its children and revoke its controlling terminal if it was the session leader. `setsid` and `setpgid` update guest state, and the host worker group remains available for supervisor cleanup.

The instance provides `/dev/null`, `/dev/ptmx`, `/dev/pts/N` and `/dev/tty`. The terminal provider handles guest controlling-terminal acquisition, foreground group queries and changes, and detach. Darwin provides PTY I/O. The broker translates Linux `TCGETS` and `TCSETS` and applies window sizes to the native terminal. The last master reference closes a lifetime channel, which revokes the guest controlling terminal. A single-threaded ARM64 process can signal itself through `kill`. Delivery uses a Linux signal frame with the guest register state, signal mask and FPSIMD state. The worker validates and restores it through `rt_sigreturn`. Cross-process and job-control signal delivery, alternate stacks, terminal stealing and exporting PTY masters through `SCM_RIGHTS` are pending.

The event layer supplies `poll` and `ppoll` readiness for native FDs and eventfd, including bounded and indefinite waits. A wait retains the open file descriptions across the blocking host call. The optional Linux signal-mask swap is pending. Windows currently has its own execution worker and FD event provider. [Linux poll implementation](https://github.com/torvalds/linux/blob/master/fs/select.c) · [Instance regression](../../tests/legacy/elf-runtime/README.md#运行时实例)

### Linux vDSO

The common ELF builder publishes a versioned RX image through `AT_SYSINFO_EHDR` on each launch and `execve`. The ARM64 image exports `__kernel_clock_gettime`, `__kernel_clock_getres`, `__kernel_gettimeofday` and `__kernel_rt_sigreturn` under `LINUX_2.6.39`. The x86-64 image exports the corresponding clock functions and `__vdso_time` under `LINUX_2.6`. The clock exports enter the same Linux clock adapter as the raw syscalls. A fast clock can use a host-specific entry or a read-only calibration page, with the syscall route available for unsupported clocks. gVisor maps such a parameter page and publishes calibrated clock values using a sequence counter. [Linux vDSO ABI](https://www.kernel.org/doc/html/latest/admin-guide/abi-stable.html#vdso) · [Linux ARM64 exports](https://github.com/torvalds/linux/blob/master/arch/arm64/kernel/vdso/vdso.lds.S) · [gVisor parameter page](https://github.com/google/gvisor/blob/5b3efba64e90f2845228f40020347220c527f9e8/pkg/sentry/kernel/vdso.go)

## Windows x86-64 smoke backend

The Windows path uses the same ELF loader, Linux initial stack, and guest memory checks. The build records SHA-256 digests and decoded instruction sites for its supported x86-64 ELF images. The worker maps each image with Win32 memory APIs, rewrites verified syscalls and selected `fs:` instructions to two-byte traps, and makes executable pages read-only before entering the guest. Syscall traps restore the Linux `RCX` and `R11` results. TLS traps preserve those registers and use the guest thread's saved FS base.

The regular launcher checks the worker's AppContainer token before execution. It passes standard streams and read-only handles for the main ELF, its interpreter, a configured guest exec path and an optional rootfs pack. `--network` grants the AppContainer internet client/server and private network client/server capabilities. [AppContainer network isolation](https://learn.microsoft.com/en-us/windows/win32/secauthz/appcontainer-isolation#network-isolation)

With Python, Zig, `ld.lld`, and `llvm-objdump` on PATH, build and run from the workspace root:

```powershell
python runtime/legacy/windows/build.py work/windows-runtime
.\work\windows-runtime\elfrun.exe run .\work\windows-runtime\static_entry_x86_64.elf ok
python tests/legacy/elf-runtime/suite.py --backend windows-runtime --windows-dir work/windows-runtime
```

The fixture prints `static entry ok` and exits with status `23`. `--engine-test` optionally produces a separate executable for checking execution under CrossOver. On Windows, the sandbox test uses the ordinary launcher to check direct host-file denial in an AppContainer.

The `--exec GUEST_PATH HOST_ELF` option binds one guest path to an approved replacement file. The worker stages the image and its initial stack before committing `execve` in the same guest process. Commit closes close-on-exec descriptors and leaves the other descriptor numbers and resources intact. A failed validation returns to the old image with its descriptors intact.

```powershell
.\work\windows-runtime\elfrun.exe run --exec ./exec_target_x86_64.elf .\work\windows-runtime\exec_target_x86_64.elf .\work\windows-runtime\static_entry_x86_64.elf exec
```

The exec fixture prints `exec image replaced` and exits with status `43`.

The thread fixture covers `ARCH_SET_FS`, `ARCH_GET_FS`, the thread-creating subset of `clone`, `CLONE_SETTLS`, parent and child TID publication, and aligned `FUTEX_WAIT/WAKE` inside one address space. Each guest thread has its own Win32 thread, register context and syscall stack. The fixture uses two distinct TLS blocks and checks both private futex wake and nonprivate clear-child-TID wake.

```powershell
.\work\windows-runtime\elfrun.exe run .\work\windows-runtime\thread_tls_x86_64.elf single
.\work\windows-runtime\elfrun.exe run .\work\windows-runtime\thread_tls_x86_64.elf multi
```

### Original Alpine musl and BusyBox on the Windows worker

Build with the extracted Alpine 3.21.3 x86-64 minirootfs. The worker verifies the `PT_INTERP` guest path and the approved interpreter image, maps both images, and enters musl with `AT_BASE` and the main ELF's `AT_ENTRY`. This profile also builds a four-thread `pthread_create` and `pthread_join` test linked against that same musl. Its anonymous mappings cover guard pages and stack release. Per-thread signal masks are stored and inherited on `clone`.

```powershell
$rootfs = 'C:\alpine\rootfs'
python runtime/legacy/windows/build.py work/windows-runtime --alpine-rootfs $rootfs
.\work\windows-runtime\elfrun.exe run --interp /lib/ld-musl-x86_64.so.1 "$rootfs\lib\ld-musl-x86_64.so.1" --argv0 /bin/busybox "$rootfs\bin\busybox" uname -m
python tests/legacy/elf-runtime/suite.py --backend windows-runtime --windows-dir work/windows-runtime --rootfs $rootfs
```

The ELF and interpreter are selected explicitly from the rootfs. On Windows, `--rootfs PACK` maps a prebuilt read-only filesystem image. The guest's file calls use the pack, and musl can map shared libraries whose digests match the Windows rewrite profiles. Guest anonymous code can be published with `mprotect` and executed on the same virtual addresses. The worker uses Win32 page reservation, commit, discard and instruction-cache APIs for these mappings.

### Original Alpine Node.js on the Windows worker

Install Alpine's `nodejs` 22.23.5 package and its dependencies into the pinned x86-64 rootfs before building with `--nodejs`. The build generates `node-rootfs.bin` and compiles the matching ELF profiles into the worker. `--engine-test` also builds the executable for CrossOver. CrossOver covers the engine only. The AppContainer denial probe runs through the ordinary launcher on Windows.

```sh
python3 runtime/legacy/windows/build.py work/windows-runtime --engine-test --nodejs --alpine-rootfs "$rootfs"
python3 tests/legacy/elf-runtime/suite.py --backend windows-runtime --windows-dir work/windows-runtime \
  --rootfs "$rootfs" --crossover-wine "$wine" --crossover-bottle "$bottle" \
  --case node.version-x86-64 --case node.eval-x86-64 --case node.v8-jit-x86-64
```

## Alpine rootfs

Use the extracted Alpine 3.21.3 AArch64 minirootfs. The build generates a native `x18` rewrite profile for its exact BusyBox and musl images. The worker reads `PT_INTERP` from the guest executable, resolves it inside the selected rootfs, checks both ELF digests, and enters musl. Symlinks and `..` resolve inside the chosen root. The current guest supports read-only files and directory listings, `cd`, stdin scripts, fork-style `clone`, `execve`, foreground waits and pipelines.

```sh
rootfs="$PWD/work/mac-linux-smoke/arm64-rootfs"
build_dir=$(mktemp -d /private/tmp/elf-runtime.XXXXXX)
sh runtime/legacy/build.sh "$build_dir" "$rootfs"
"$build_dir/elfrun" run --rootfs "$rootfs" /bin/sh -c \
  'cat /etc/alpine-release; printf "hello\n" | wc -c'
```

This prints `3.21.3` and `6`. Build with Xcode Command Line Tools and Python 3. Keep the launcher and its signed helper together under `/private/tmp` for local launches.

The base Alpine profile uses the host's 16 KiB page size and covers the pinned BusyBox and musl pair. The application profiles below add selected shared libraries. Writable rootfs layers, `apk` inside the worker, job control and general guest signal delivery are future work.

```sh
python3 tests/legacy/elf-runtime/suite.py --backend macos-runtime --control-dir work \
  --rootfs "$rootfs"
```

### Linux FD events

`core/fd_events.h` defines the host operations for epoll and eventfd. The common syscall adapter marshals Linux event records for AArch64 and x86-64. Registrations use the guest FD number and borrow the open file description. Its final release removes the associated registrations. A new registration receives a different token so queued events for an old registration cannot be delivered to a reused FD.

On macOS, kqueue watches pipe endpoints and the readiness notifications for eventfd counters. On Windows, condition variables wake eventfd waiters and `PeekNamedPipe` supplies pipe read readiness. Both hosts support level-triggered waits with a null signal mask. A blocking wait leases the queue, releases worker locks and revalidates the guest output buffer after reacquiring them. Linux runs the same regression source against its own syscalls.

An inherited Windows output pipe can retain its blocking host transport when the handle lacks permission to change its wait mode. Pipes created by the worker set their host mode when the guest requests nonblocking writes.

### Host TCP

The worker maps Linux IPv4 and IPv6 TCP sockets onto native sockets. `core/socket.c` translates Linux addresses, the supported socket options and errors. Sockets share the guest FD table's open descriptions and close-on-exec handling. Blocking calls retain the socket and stage guest buffers while the worker releases its locks. The socket joins the same `epoll` queue as pipes and eventfd. macOS uses kqueue filters, and Windows polls socket readiness with `WSAPoll` in its existing timed wait. [Microsoft WSAPoll documentation](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-wsapoll)

Build the macOS worker with `ELFRUN_BUILD_NETWORK=1` to sign it with both client and server network entitlements. On Windows, pass `--network` to `elfrun run`. The native Windows AppContainer applies its own loopback policy. The compatibility test uses the engine binary under CrossOver. [Apple's App Sandbox network entitlements](https://developer.apple.com/documentation/xcode/configuring-the-macos-app-sandbox) · [Windows loopback policy](https://learn.microsoft.com/en-us/windows/apps/develop/networking/sockets)

The `net.tcp-http` fixture covers nonblocking and blocking connect, address truncation, refused connect, epoll readiness, vectored I/O and half-closing each direction. The Node HTTP cases run the original Alpine Node and libuv over localhost. [Test commands](../../tests/legacy/elf-runtime/README.md)

### musl threads on macOS

The worker maps a supported shared-address-space Linux `clone` to a host pthread. It installs the child's guest stack and `TPIDR_EL0` value, publishes the requested parent and child TIDs, and releases a shared futex waiter after clearing the exit TID. Futex waits recheck the word under the process lock and release that lock while sleeping. The worker supports wait, wake, bitsets, and requeue within the same address space, including musl's join and condition-variable paths.

AOT stubs look up the virtual `x18` through a pthread key allocated for the worker. The worker verifies the Darwin `TPIDRRO_EL0` layout on each host thread before entering the guest, and each thread's virtual `x18` and Linux TLS have separate storage. The [musl regression commands](../../tests/legacy/elf-runtime/THREADING.md) run the same test ELF files and loader on macOS and Linux.

### Original Alpine Node.js on the macOS worker

The opt-in profile starts the Alpine AArch64 `nodejs-22.23.5-r0` PIE with the original musl. Build it from an Alpine 3.21.3 AArch64 rootfs that has that Node package, its dependencies, and the matching `openssl-dbg` package. The build uses OpenSSL's ARM mapping symbols to distinguish its instructions from tables embedded in `.text`. The worker checks each approved shared library's SHA-256 and installs its load segments into the existing `MAP_JIT` arena. musl still resolves symbols, applies relocations, and runs initializers.

```sh
rootfs=/path/to/alpine-node-rootfs
build_dir=$(mktemp -d /private/tmp/elf-runtime.XXXXXX)
ELFRUN_ALPINE_NODE_PROFILE=1 sh runtime/legacy/build.sh "$build_dir" "$rootfs"
"$build_dir/elfrun" run --rootfs "$rootfs" /usr/bin/node --version
"$build_dir/elfrun" run --rootfs "$rootfs" /usr/bin/node -p '40+2'
```

`--version` prints `v22.23.5`. Default JavaScript evaluation prints `42` and exits successfully. The [Node regression](../../tests/legacy/elf-runtime/README.md#macos-syscall-入口桩和原版-nodev8) also checks TurboFan and executes a compiled Wasm function. The profile uses its approved PIE and libraries. The nodejs.org ARM64 Linux build examined here has a fixed-address executable layout and needs a different address-space path.

## Alpine CPython

Install Alpine's `python3` into a copy of the matching Alpine 3.21.3 rootfs. The profile records the Python ELF, packaged native extension modules and their declared ELF dependencies. On Apple Silicon, install `openssl-dbg` from the same OpenSSL build as the rootfs's `libcrypto3` and `libssl3`.

```sh
ELFRUN_ALPINE_PYTHON_PROFILE=1 sh runtime/legacy/build.sh "$build_dir" "$rootfs"
"$build_dir/elfrun" run --rootfs "$rootfs" /usr/bin/python3 -c 'print(40+2)'
"$build_dir/elfrun" run --rootfs "$rootfs" /usr/bin/python3 /app/main.py
```

On Windows, build with `--alpine-rootfs` and `--python3`. The build packages the selected rootfs's regular files into `python-rootfs.bin`. Add scripts before packing and pass their guest paths to Python. Windows reports directories inferred from the packaged files.

```powershell
python runtime/legacy/windows/build.py work/windows-runtime --alpine-rootfs "$rootfs" --python3
.\work\windows-runtime\elfrun.exe run --rootfs .\work\windows-runtime\python-rootfs.bin --interp /lib/ld-musl-x86_64.so.1 "$rootfs\lib\ld-musl-x86_64.so.1" --argv0 /usr/bin/python3 "$rootfs\usr\bin\python3.12" -c 'print(40+2)'
```

Guest script and standard-library files are read-only. Native extensions come from the rootfs used to generate the profile, and a rebuild is required when adding extensions or updating their binaries. [Python regression commands](../../tests/legacy/elf-runtime/README.md#alpine-python3)

## Alpine CLI tools

Install the original `ripgrep`, `vim` and `tmux` packages in the matching Alpine 3.21.3 rootfs. Build with `ELFRUN_ALPINE_CLI_PROFILE=1` on macOS or with `--alpine-rootfs` and `--cli-tools` on Windows. The Windows build packages the rootfs as `cli-rootfs.bin`.

ripgrep uses zero-time FD readiness checks and replaces pages inside its own private anonymous mappings for allocator arenas. The workers check the complete range before accepting a fixed replacement. Windows also uses a waitable timer for relative guest sleeps. [Windows timer API](https://learn.microsoft.com/en-us/windows/win32/api/synchapi/nf-synchapi-setwaitabletimer)

The Vim regression edits a buffer in Ex mode with the rootfs mounted read-only. The tmux version probe runs on the workers. The original Alpine tmux passes the detached two-pane test on Linux and in the macOS runtime instance. The test creates a server, opens two panes, reads each pane's output with `capture-pane` and shuts down the server. [CLI regressions](../../tests/legacy/elf-runtime/README.md#alpine-cli-工具) · [tmux server source](https://github.com/tmux/tmux/blob/3.5a/server.c) · [tmux pane spawning source](https://github.com/tmux/tmux/blob/3.5a/spawn.c)

Guest `mprotect(RWX)` keeps ordinary writable bytes at the Linux address. On execution, the worker translates the page into its existing `MAP_JIT` arena. Translated address formation, literal loads and call link registers use the guest address. Local control flow can remain in the executable shadow. On entry to a guest page the worker compares its source bytes and publishes a new immutable generation when they change. Older generations stay in the arena for the lifetime of the guest image. The worker retains the App Sandbox and its existing JIT entitlement.

When an anonymous code page is `RX`, the worker can publish its entry in an atomic lookup table. An indirect call from ELF text links on its first valid admission. Indirect branches from a sealed generated page can use the same table. The gate checks the original page address and restores registers before entering its executable shadow. Mapping changes and `MADV_DONTNEED` remove the published entry before changing the source page. A thread that already took the old entry can finish in its immutable shadow. A writable source, an unknown address, or a lookup collision uses normal admission.

### Lightweight Linux syscall entry

AArch64 sites that load a supported constant into `x8` immediately before `svc #0` can branch to a nearby veneer. It handles `getpid`, `getuid`, `geteuid`, `getgid`, and `getegid` without entering the signal handler. It checks `x8` at runtime and restores caller state before using the existing signal dispatcher for other values. The cached PID is refreshed in the child after fork. `ELFRUN_SYSCALL_STATS=1` counts signal dispatches without logging each syscall.

## Freestanding static PIE

The macOS worker also exercises a bounded JIT profile through its ordinary ELF entry point. A freestanding AArch64 ELF maps one shared backing object twice, writes code through the guest RW address, and calls it through the guest RX address. The worker tracks 4 KiB code generations inside a 16 KiB host mapping and keeps retired slots live until all active calls return. AArch64 call veneers use the published version directly on a cache hit. The [ELF JIT tests](../../tests/legacy/elf-runtime/README.md#真实-linux-elf-的-jit-失效和执行租约) cover store decoding, publication across guest threads, and the number and cost of execute faults.

The standalone profile supports PIEs without guest TLS or `x18` dependencies, with one executable `PT_LOAD` and load segments that occupy disjoint Darwin pages. The fixture keeps instructions and data in distinct segments. The host page size is the guest page size for this profile as well.

From the workspace root on Apple Silicon, build the launcher and its ad-hoc signed worker with Xcode Command Line Tools. Keep them together in the build directory. Use a directory under `/private/tmp` for local testing so macOS can initialize the worker sandbox.

```sh
build_dir=$(mktemp -d /private/tmp/elf-runtime.XXXXXX)
sh runtime/legacy/build.sh "$build_dir"
"$build_dir/elfrun" run /path/to/aarch64-static-pie.elf argument
```

To build a compatible fixture from the test suite, use Clang and an ELF linker. The example uses `rust-lld` from the local Rust toolchain.

```sh
fixture=tests/legacy/elf-runtime/fixtures/static_entry_aarch64.S
lld="$(rustc --print sysroot)/lib/rustlib/aarch64-apple-darwin/bin/rust-lld"
xcrun clang --target=aarch64-linux-gnu -c "$fixture" -o "$build_dir/static.o"
"$lld" -flavor gnu -pie --no-dynamic-linker -z max-page-size=16384 \
  "$build_dir/static.o" -o "$build_dir/static.elf"
"$build_dir/elfrun" run "$build_dir/static.elf" ok
```

The fixture prints `static entry ok` and exits with status `23`. The suite checks this result, a bad argument, and the App Sandbox and descriptor allowlist with independent positive controls.

```sh
python3 tests/legacy/elf-runtime/suite.py --backend macos-runtime --control-dir work
```
