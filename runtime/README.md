# Linux ELF runtime

The Apple Silicon macOS worker runs AArch64 Linux code natively inside an App Sandbox. It can start freestanding static PIEs and the original BusyBox and musl from the Alpine 3.21.3 AArch64 minirootfs. The launcher holds the selected root directory and serves read-only file operations over an inherited channel. The worker receives read-only file descriptors and serialized directory listings. The signed worker uses ordinary macOS process and memory APIs.

- `core/elf.c` validates the ELF and builds a load plan in guest addresses.
- `core/linux.c` builds the guest stack and auxiliary vector and dispatches Linux AArch64 and x86-64 syscalls.
- `core/fd_table.c` owns guest descriptor numbers, close-on-exec flags and reference-counted open file descriptions. Each resource provider supplies the operation that releases its backing resource.
- `macos/` provides the launcher and rootfs broker, worker sandbox, native mapping and code publication, ARM64 trap and resume paths, and the Darwin implementation of guest file and process operations.
- `windows/` provides the Windows launcher, AppContainer worker, and x86-64 execution backend.
- `cli/` is the `vmia` command for macOS: `images.c` (image lookup, import, pull, commit, rootfs packing), `instances.c` (run, exec, ps, stop, rm), `runtime_locate.c` (state directories, locating or building the runtime, the x86-64 CrossOver path), `gui.c` (PTY proxy, display threads, screenshots); `vmia.c` keeps `main`, the usage text and common helpers.
- `display/` holds the host-side display stack of the `vmia` command: the Wayland compositor (`wayland.c`), the display interface it draws through (`display_hal.h`), and its Cocoa implementation (`display_cocoa.m`). It is not part of any worker.
- The independent [ELF runtime suite](../tests/elf-runtime/README.md) contains the fixtures and adapters for all backends.

## Host-backed Linux ABI

The runtime targets trusted Linux applications on general-purpose hosts. Linux defines the contract seen by the ELF. Share the syscall ABI, guest file descriptor semantics, and loader across platforms. Use native host resources for the implementation. On Linux, matching-architecture applications can use the kernel's ELF loader and syscalls directly, including its vDSO. The implemented compatibility workers are `macos/` and `windows/`.

gVisor provides a map of the Linux interfaces an application can observe. Its Platform handles entry and address spaces, the Sentry owns Linux task and resource state, and the Gofer supplies filesystem access. Its source separates `loader`, `syscalls`, `kernel`, `mm`, `vfs`/`fsimpl`, and `socket`. `directfs` and `hostinet` show how to narrow the emulation when host resources are suitable. [Architecture](https://gvisor.dev/docs/architecture_guide/intro/) · [Sentry source](https://github.com/google/gvisor/tree/5b3efba64e90f2845228f40020347220c527f9e8/pkg/sentry) · [Directfs](https://gvisor.dev/docs/user_guide/filesystem/#directfs) · [Host networking](https://gvisor.dev/docs/architecture_guide/networking/)

WSL 1 is the closer reference for delegation. It hosts unmodified ELFs and translates operations into Windows services wherever their semantics are compatible. Linux-specific operations are implemented by its compatibility layer. Its drivers and pico processes have access to NT kernel internals, including process creation primitives used by `fork`. A normal user-mode worker needs its own execution entry and process lifecycle adapter. [Microsoft's WSL 1 architecture](https://learn.microsoft.com/en-us/previous-versions/windows/desktop/cmdline/wsl-architectural-overview)

| Subsystem | Linux state to keep | Host to use |
| --- | --- | --- |
| Execution and memory | ELF and TLS ABI, syscall entry, Linux page protections, fixed mappings, JIT visibility | Host threads and virtual memory. Adapt page granularity and executable mappings in each worker. |
| Filesystem and FD I/O | Root and mount lookup, Linux symlinks and metadata, FD numbers, shared open descriptions and close-on-exec | Host-backed files and directories for mounted paths, with small synthetic `/proc`, `/sys` and `/dev` surfaces driven by workloads. |
| Sockets and events | Linux address and option structures, errors, descriptor lifetime and epoll semantics | Host TCP/UDP and local sockets. Integrate socket readiness with epoll, kqueue or Windows I/O alongside pipes, eventfd and timers. |
| Processes, threads and signals | `clone`, `execve`, wait status, TLS, futex keys and signal masks/delivery | Host processes, threads and wait primitives. Windows `fork` rebuilds the parent from a snapshot in a new worker (x64 shadow engine). |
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

### Execution engines on macOS

The worker has two engines and picks one per program, at start and again at every `execve`.

| Engine | Programs | How it runs guest code |
| --- | --- | --- |
| native (in place) | static PIEs; dynamic PIEs whose program and musl match a build-time profile; static `ET_EXEC` with `ELFRUN_NATIVE_REBASE=1` | Maps the image and executes it directly. Instructions the host cannot run as-is (`svc`, `TPIDR_EL0`, `x18`) are rewritten before execution, from a build-time profile or by a runtime scan. Guest JIT code goes through write watches and a dual mapping (`guest_code.c`, `guest_jit.c`). |
| shadow (translation) | dynamic PIEs without a profile; fixed-address `ET_EXEC`; everything a shadow-engine process `execve`s | Guest code pages are data to the host. Each page is translated into a shadow bank and run from there (`fixed_native.c` with `arch/aarch64/`). The image keeps its guest addresses; a 4 GiB reservation backs low fixed addresses. |

A native process can `execve` into the shadow engine; a shadow process stays on it. The selection rules and the plan for them are in [refactor/01-engines.md](refactor/01-engines.md). The former Unicorn backend for fixed-address ELF and its load-time AOT are archived in [archive/exec-legacy](../archive/exec-legacy/README.md).

### Experimental native rebase for static ARM64 ELF

`ELFRUN_NATIVE_REBASE=1` selects the native engine for a static `ET_EXEC` instead of the shadow engine. The loader slides the whole image and adjusts pointer slots described by retained static relocations or ELF constructor and destructor tables. A fault on an old linked address can resolve a guest code target or replay a supported integer load or store, including register pairs, after checking permissions across the full access. The application must follow the native worker's ARM64 register ABI. This prototype resolves individual faults through the runtime. Fixed dynamic images and images whose rebase plan fails use the shadow engine.

### UDP, DNS and the Claude Code installer on macOS

The network-enabled worker uses Darwin IPv4 and IPv6 UDP sockets. The Linux FD layer preserves the datagram boundary, source address and truncation semantics, and passes socket readiness to the same poll and epoll providers. Guest resolvers read the rootfs's `/etc/resolv.conf`. Use nameservers the host can reach. The live regression copies an explicit resolver configuration into a disposable rootfs.

With an Alpine 3.21.3 ARM64 rootfs containing Bash, curl, CA certificates and the matching OpenSSL debug package, enable the install-tool profiles and the existing sandbox network entitlements. The profiles also cover the Alpine zstd executable when present.

```sh
ELFRUN_BUILD_NETWORK=1 ELFRUN_ALPINE_INSTALL_TOOLS=1 \
  sh runtime/build.sh "$build" "$rootfs"
"$build/elfrun" instance --rootfs "$rootfs" --home "$home" /tmp/elfrun-install.sock
```

The installation regression starts with an empty home and reaches the official installer and release endpoints through guest curl. It checks that the published ELF matches the release manifest and executes the installed launcher after an instance restart. [Installer regression](../tests/elf-runtime/README.md#官方安装脚本端到端回归)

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

The broker mounts the Alpine rootfs read-only, mounts the selected host directory at the guest's `$HOME` (`/root`) when `--home` is supplied, and creates private writable `/tmp` storage for each instance. A clean stop removes that scratch storage. A new instance pointed at the same home directory sees the installed files. Each worker keeps a directory handle for its cwd. Open directory FDs keep their identity after a rename, and relative `*at` operations use that handle. File publication uses native `fsync` and same-mount `renameat`. Cross-mount renames return Linux `EXDEV`. [Writable mount regression](../tests/elf-runtime/README.md#可写挂载与安装回归)

Pathname `AF_UNIX` stream sockets and `socketpair` use native Darwin sockets. The broker locates pathname sockets under an instance-private host directory. `SCM_RIGHTS` transfers native-backed files, pipes, standard streams and PTY slave descriptors. It preserves the underlying open-file offset, and `MSG_CMSG_CLOEXEC` sets the recipient's guest descriptor flag. For `SO_PEERCRED`, the worker maps verified host peer UID and GID into the guest. Socketpairs report the creator's guest PID. Brokered pathname connections report PID 0 for the unmapped peer.

The supervisor serializes process, process group and session changes in a shared table. A native fork child resumes guest execution after registration. Darwin process-exit events release its group membership, reparent its children and revoke its controlling terminal if it was the session leader. `setsid` and `setpgid` update guest state, and the host worker group remains available for supervisor cleanup.

The instance provides `/dev/null`, `/dev/ptmx`, `/dev/pts/N` and `/dev/tty`. The terminal provider handles guest controlling-terminal acquisition, foreground group queries and changes, and detach. Darwin provides PTY I/O. The broker translates Linux `TCGETS` and `TCSETS` and applies window sizes to the native terminal. The last master reference closes a lifetime channel, which revokes the guest controlling terminal. A single-threaded ARM64 process can signal itself through `kill`. Delivery uses a Linux signal frame with the guest register state, signal mask and FPSIMD state. The worker validates and restores it through `rt_sigreturn`. Cross-process and job-control signal delivery, alternate stacks, terminal stealing and exporting PTY masters through `SCM_RIGHTS` are pending.

The event layer supplies `poll` and `ppoll` readiness for native FDs and eventfd, including bounded and indefinite waits. A wait retains the open file descriptions across the blocking host call. The optional Linux signal-mask swap is pending. Windows currently has its own execution worker and FD event provider. [Linux poll implementation](https://github.com/torvalds/linux/blob/master/fs/select.c) · [Instance regression](../tests/elf-runtime/README.md#运行时实例)

### Linux vDSO

The common ELF builder publishes a versioned RX image through `AT_SYSINFO_EHDR` on each launch and `execve`. The ARM64 image exports `__kernel_clock_gettime`, `__kernel_clock_getres`, `__kernel_gettimeofday` and `__kernel_rt_sigreturn` under `LINUX_2.6.39`. The x86-64 image exports the corresponding clock functions and `__vdso_time` under `LINUX_2.6`. The clock exports enter the same Linux clock adapter as the raw syscalls. A fast clock can use a host-specific entry or a read-only calibration page, with the syscall route available for unsupported clocks. gVisor maps such a parameter page and publishes calibrated clock values using a sequence counter. [Linux vDSO ABI](https://www.kernel.org/doc/html/latest/admin-guide/abi-stable.html#vdso) · [Linux ARM64 exports](https://github.com/torvalds/linux/blob/master/arch/arm64/kernel/vdso/vdso.lds.S) · [gVisor parameter page](https://github.com/google/gvisor/blob/5b3efba64e90f2845228f40020347220c527f9e8/pkg/sentry/kernel/vdso.go)

## Linux x86-64 host

`linux/` runs x86-64 Linux programs on an x86-64 Linux host, with one of two engines (`linux/engine.h`): the shadow engine translates guest code block by block into a code bank as it runs, and the AOT engine translates the program before it starts. Both keep the guest's code and data at the guest's own addresses. It exists for development and verification, so the regression suite and syscall tests can run in any container and in CI. It is not a product: there is no launcher and no sandbox, and the guest's standard streams and pipes are host descriptors.

The guest's root is the host directory `ELFRUN_ROOT` (default `/`), which its paths, `..` and symbolic links cannot leave (`host/posix/dir_fs.c`). `/proc`, `/dev` and `/sys` are the runtime's own file systems, and every file system call goes through `core/sys_file.c`. Dynamically linked programs run through the interpreter their `PT_INTERP` names, read from that root: the host's own glibc programs with the default root, or an unpacked Alpine minirootfs.

Each guest thread is a host thread (`clone` with the flags `pthread_create` passes); its guest tid is the host's. `fork` forks the worker. `vfork` (and `clone(CLONE_VM|CLONE_VFORK)`, as `posix_spawn` uses) runs the child on the parent's thread in the parent's memory until it calls `execve` or exits; only then does the worker fork, and the parent's `vfork` returns. `execve` reads the program through the mount table (`core/sys_exec.c`: execute permission, `#!` scripts as Linux runs them, argv and envp copied out), then the worker unmaps the guest, loads the new image (`linux/program.c`) and enters it on the same engine. `wait4` and signals to other processes go to the host. So shells run pipelines and external commands, and Python's `subprocess` and `threading` work. Not yet: guest signal handlers, `execve` from a process with more than one thread, epoll ([known defects](refactor/90-known-defects.md#文件系统和动态链接待办根文件系统之后)).

Guest memory lives below the lowest host mapping, so the worker must be a position-independent executable. There is no engine that runs guest instructions directly on the host CPU: it would see them unfiltered, so it could enforce no instruction policy and stop at no safe point. Translation costs nothing measurable on straight-line code. Indirect jumps, calls through pointers and returns check the block their site last went to, then the engine's table, inline and without switching stacks or saving RFLAGS; they remain 1.5 to 2 times slower than on the host ([measurements](refactor/05-engine.md), [what is left](refactor/90-known-defects.md#引擎待办aot-与指令策略之后)).

```sh
sh runtime/linux/build.sh "$build"
"$build/elfrun-linux" /bin/ls -la                       # a host program, dynamically linked
ELFRUN_ROOT=$rootfs "$build/elfrun-linux" /bin/busybox ls / # a program of another root file system
sh tests/linux/run.sh            # builds the worker and the guest programs (needs zig), runs them under both engines
ELFRUN_TEST_ROOTFS=$rootfs sh tests/linux/run.sh   # also runs programs of an x86-64 root file system
```

The shadow engine is the one the Windows x64 shadow build uses (`engine/shadow/x86_64.c`, with the translator in `arch/x86_64/`); `linux/shadow.c` supplies its host primitives. Translated code finds its per-thread state through the GS base, which points to the guest thread's block (`LinuxGuestThread`, the same shape as the Windows TEB at `X86_THREAD_BLOCK_SELF` and `X86_THREAD_BLOCK_STATE`); the FS base stays the host's, and translated code reads the guest's from its thread state. Write watches on writable guest code are `mprotect` plus `SIGSEGV`; `linux/memory.c` invalidates translations before every guest `mmap(MAP_FIXED)`, `munmap`, `mprotect`, `mremap` and discarding `madvise`. `ELFRUN_ENGINE=shadow|aot` selects the engine; the default is `aot`. The Windows x64 shadow build has the same two modes, instruction policy and CPU baselines (`elfrun run --engine aot|shadow --insn-policy POLICY --cpu=BASELINE`, read by the same `x86_shadow_configure`); its AOT cache is `%LOCALAPPDATA%\vmia\cache` (or `%ELFRUN_CACHE_DIR%`), a directory the launcher opens for the sandboxed worker (`windows/content_cache.h`).

The guest runs as root unless told otherwise: `ELFRUN_USER=UID[:GID]` (the Linux and macOS workers; `--user` for `elfrun run` on Windows and `vmia run`) makes its first process that user, without capabilities, and the owner of the host files that record none. Owners the guest gives host files are kept in their `user.vmia.owner` extended attribute (the `VMIA.OWNER` EA on Windows); core/ makes every permission decision. Set-user-ID and set-group-ID bits count at `execve` only with `ELFRUN_ALLOW_SETUID=1` (`--allow-setuid`). See `refactor/15-credentials.md`.

The AOT engine is the same engine in its ahead-of-time mode (`engine/shadow/x86_64_image.c`). Before the guest starts it translates every block of the program reachable from the ELF entry and the function symbols, through direct branches and call returns, into a code bank of its own, and links the direct branches between them. Code that only pointers reach, and code the guest writes at run time, is translated when first jumped to; no guest instruction runs untranslated. The translated image is kept in a content cache (`host/posix/content_cache.h`: `$ELFRUN_CACHE_DIR`, `$XDG_CACHE_HOME/elfrun` or `~/.cache/elfrun`; `ELFRUN_CACHE_DIR=` turns it off) under a SHA-256 key covering the translator version, the instruction policy, the entry points and the address and contents of the image's code. Blocks reach the trampolines through stubs at the start of their bank, so the code depends only on the bank's and the guest's addresses: the next run maps the bank at the same address and uses it as it is. The worker caps guest memory at 2^46, so the guest layout, and with it the key, is the same on every run.

Guest code only ever runs translated: guest memory is never host-executable, instructions that would enter a kernel or change the worker's thread state (`INT n`, `SYSENTER`, far branches, segment loads, FSGSBASE, `WRPKRU`, `XRSTOR`) do what Linux does for a 64-bit process, and code banks are never writable and executable at once. The Linux worker also installs a seccomp filter that kills any 32-bit or x32 system call; `ELFRUN_UNSAFE_NO_SECCOMP=1` leaves it out, for debugging only. What this does not cover yet is in `refactor/16-isolation.md`.

`ELFRUN_INSN_POLICY` sets what the engines do with instructions that reveal the host (`arch/x86_64/insn_policy.h`): CPUID, RDTSC, RDTSCP, RDRAND and RDSEED each run as they are, are emulated, or are forbidden and raise `SIGILL`; emulated CPUID applies `cpuid-clear`/`cpuid-set` masks, emulated RDTSC reads monotonic nanoseconds. For example `ELFRUN_INSN_POLICY=cpuid=emulate,rdtsc=emulate,rdrand=forbid,cpuid-clear=1:0:ecx:0x80000000`. The translator ends a block at such an instruction and hands it to the engine with every guest register saved, the same safe point as a system call; that is also where a snapshot stops a thread.

A guest fault ends the process with that signal, as Linux does without a handler: guest signal delivery is not implemented yet. The plan for the rest is [refactor/06-hosts.md](refactor/06-hosts.md#63-linux-宿主).

## Windows x86-64 smoke backend

The Windows path uses the same ELF loader, Linux initial stack, and guest memory checks. The build records SHA-256 digests and decoded instruction sites for its supported x86-64 ELF images. The worker maps each image with Win32 memory APIs, rewrites verified syscalls and selected `fs:` instructions to two-byte traps, and makes executable pages read-only before entering the guest. Syscall traps restore the Linux `RCX` and `R11` results. TLS traps preserve those registers and use the guest thread's saved FS base.

The regular launcher checks the worker's AppContainer token before execution. It passes standard streams and read-only handles for the main ELF, its interpreter, a configured guest exec path, an optional rootfs pack and an optional mounted directory. Everything else the worker starts with is in its options (`windows/worker.h`), which the launcher writes into a section the worker can only read: the guest's argv and environment, `--mount /GUEST=HOST_DIR[:ro]`, `--trace[=CATEGORIES]`, `--stats`, and the guest's identity, `--user UID[:GID]` and `--allow-setuid` (by default `ELFRUN_USER` and `ELFRUN_ALLOW_SETUID` from the launcher's environment; root otherwise, see `refactor/15-credentials.md`). The worker's own Windows environment holds only `ELFRUN_TRACE`, when the launcher's has it. The launcher is the instance's broker (`windows/broker.h`, `refactor/13-broker.md`): it puts the worker in a job object that ends every process of the instance when the launcher ends, reports every process's death to the instance's process table, and imports host handles between them. The guest gets the caller's environment, with `PATH=/usr/bin:/bin` and `HOME=/root` in place of the Windows values; `--env-clear` starts it empty, and `--env NAME=VALUE` or `--env NAME` sets or passes one variable. `runtime/tools/wine_smoke.sh` runs the guest smoke test with the engine-test build under wine and compares the failures with `tests/windows/smoke_expected_failures.txt`. `--network` grants the AppContainer internet client/server and private network client/server capabilities. [AppContainer network isolation](https://learn.microsoft.com/en-us/windows/win32/secauthz/appcontainer-isolation#network-isolation)

With Python, Zig, `ld.lld`, and `llvm-objdump` on PATH, build and run from the workspace root:

```powershell
python runtime/windows/build.py work/windows-runtime
.\work\windows-runtime\elfrun.exe run .\work\windows-runtime\static_entry_x86_64.elf ok
python tests/elf-runtime/suite.py --backend windows-runtime --windows-dir work/windows-runtime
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
python runtime/windows/build.py work/windows-runtime --alpine-rootfs $rootfs
.\work\windows-runtime\elfrun.exe run --interp /lib/ld-musl-x86_64.so.1 "$rootfs\lib\ld-musl-x86_64.so.1" --argv0 /bin/busybox "$rootfs\bin\busybox" uname -m
python tests/elf-runtime/suite.py --backend windows-runtime --windows-dir work/windows-runtime --rootfs $rootfs
```

The ELF and interpreter are selected explicitly from the rootfs. On Windows, `--rootfs PACK` maps a prebuilt read-only filesystem image. The guest's file calls use the pack, and musl can map shared libraries whose digests match the Windows rewrite profiles. Guest anonymous code can be published with `mprotect` and executed on the same virtual addresses. The worker uses Win32 page reservation, commit, discard and instruction-cache APIs for these mappings.

### Original Alpine Node.js on the Windows worker

Install Alpine's `nodejs` 22.23.5 package and its dependencies into the pinned x86-64 rootfs before building with `--nodejs`. The build generates `node-rootfs.bin` and compiles the matching ELF profiles into the worker. `--engine-test` also builds the executable for CrossOver. CrossOver covers the engine only. The AppContainer denial probe runs through the ordinary launcher on Windows.

```sh
python3 runtime/windows/build.py work/windows-runtime --engine-test --nodejs --alpine-rootfs "$rootfs"
python3 tests/elf-runtime/suite.py --backend windows-runtime --windows-dir work/windows-runtime \
  --rootfs "$rootfs" --crossover-wine "$wine" --crossover-bottle "$bottle" \
  --case node.version-x86-64 --case node.eval-x86-64 --case node.v8-jit-x86-64
```

## Alpine rootfs

Use the extracted Alpine 3.21.3 AArch64 minirootfs. The build generates a native `x18` rewrite profile for its exact BusyBox and musl images. The worker reads `PT_INTERP` from the guest executable, resolves it inside the selected rootfs, checks both ELF digests, and enters musl. Symlinks and `..` resolve inside the chosen root. The current guest supports read-only files and directory listings, `cd`, stdin scripts, fork-style `clone`, `execve`, foreground waits and pipelines.

```sh
rootfs="$PWD/work/mac-linux-smoke/arm64-rootfs"
build_dir=$(mktemp -d /private/tmp/elf-runtime.XXXXXX)
sh runtime/build.sh "$build_dir" "$rootfs"
"$build_dir/elfrun" run --rootfs "$rootfs" /bin/sh -c \
  'cat /etc/alpine-release; printf "hello\n" | wc -c'
```

This prints `3.21.3` and `6`. Build with Xcode Command Line Tools and Python 3. Keep the launcher and its signed helper together under `/private/tmp` for local launches.

The base Alpine profile uses the host's 16 KiB page size and covers the pinned BusyBox and musl pair. The application profiles below add selected shared libraries. Writable rootfs layers, `apk` inside the worker, job control and general guest signal delivery are future work.

```sh
python3 tests/elf-runtime/suite.py --backend macos-runtime --control-dir work \
  --rootfs "$rootfs"
```

### Linux FD events

`core/fd_events.h` defines the host operations for epoll and eventfd. The common syscall adapter marshals Linux event records for AArch64 and x86-64. Registrations use the guest FD number and borrow the open file description. Its final release removes the associated registrations. A new registration receives a different token so queued events for an old registration cannot be delivered to a reused FD.

On macOS, kqueue watches pipe endpoints and the readiness notifications for eventfd counters. On Windows, condition variables wake eventfd waiters and `PeekNamedPipe` supplies pipe read readiness. Both hosts support level-triggered waits with a null signal mask. A blocking wait leases the queue, releases worker locks and revalidates the guest output buffer after reacquiring them. Linux runs the same regression source against its own syscalls.

An inherited Windows output pipe can retain its blocking host transport when the handle lacks permission to change its wait mode. Pipes created by the worker set their host mode when the guest requests nonblocking writes.

### Host TCP

The worker maps Linux IPv4 and IPv6 TCP sockets onto native sockets. `core/socket.c` translates Linux addresses, the supported socket options and errors. Sockets share the guest FD table's open descriptions and close-on-exec handling. Blocking calls retain the socket and stage guest buffers while the worker releases its locks. The socket joins the same `epoll` queue as pipes and eventfd. macOS uses kqueue filters, and Windows polls socket readiness with `WSAPoll` in its existing timed wait. [Microsoft WSAPoll documentation](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-wsapoll)

Build the macOS worker with `ELFRUN_BUILD_NETWORK=1` to sign it with both client and server network entitlements. On Windows, pass `--network` to `elfrun run`. The native Windows AppContainer applies its own loopback policy. The compatibility test uses the engine binary under CrossOver. [Apple's App Sandbox network entitlements](https://developer.apple.com/documentation/xcode/configuring-the-macos-app-sandbox) · [Windows loopback policy](https://learn.microsoft.com/en-us/windows/apps/develop/networking/sockets)

The `net.tcp-http` fixture covers nonblocking and blocking connect, address truncation, refused connect, epoll readiness, vectored I/O and half-closing each direction. The Node HTTP cases run the original Alpine Node and libuv over localhost. [Test commands](../tests/elf-runtime/README.md)

### musl threads on macOS

The worker maps a supported shared-address-space Linux `clone` to a host pthread. It installs the child's guest stack and `TPIDR_EL0` value, publishes the requested parent and child TIDs, and releases a shared futex waiter after clearing the exit TID. Futex waits recheck the word under the process lock and release that lock while sleeping. The worker supports wait, wake, bitsets, and requeue within the same address space, including musl's join and condition-variable paths.

AOT stubs look up the virtual `x18` through a pthread key allocated for the worker. The worker verifies the Darwin `TPIDRRO_EL0` layout on each host thread before entering the guest, and each thread's virtual `x18` and Linux TLS have separate storage. The [musl regression commands](../tests/elf-runtime/THREADING.md) run the same test ELF files and loader on macOS and Linux.

### Original Alpine Node.js on the macOS worker

The opt-in profile starts the Alpine AArch64 `nodejs-22.23.5-r0` PIE with the original musl. Build it from an Alpine 3.21.3 AArch64 rootfs that has that Node package, its dependencies, and the matching `openssl-dbg` package. The build uses OpenSSL's ARM mapping symbols to distinguish its instructions from tables embedded in `.text`. The worker checks each approved shared library's SHA-256 and installs its load segments into the existing `MAP_JIT` arena. musl still resolves symbols, applies relocations, and runs initializers.

```sh
rootfs=/path/to/alpine-node-rootfs
build_dir=$(mktemp -d /private/tmp/elf-runtime.XXXXXX)
ELFRUN_ALPINE_NODE_PROFILE=1 sh runtime/build.sh "$build_dir" "$rootfs"
"$build_dir/elfrun" run --rootfs "$rootfs" /usr/bin/node --version
"$build_dir/elfrun" run --rootfs "$rootfs" /usr/bin/node -p '40+2'
```

`--version` prints `v22.23.5`. Default JavaScript evaluation prints `42` and exits successfully. The [Node regression](../tests/elf-runtime/README.md#macos-syscall-入口桩和原版-nodev8) also checks TurboFan and executes a compiled Wasm function. The profile uses its approved PIE and libraries. The nodejs.org ARM64 Linux build examined here has a fixed-address executable layout and needs a different address-space path.

## Alpine CPython

Install Alpine's `python3` into a copy of the matching Alpine 3.21.3 rootfs. The profile records the Python ELF, packaged native extension modules and their declared ELF dependencies. On Apple Silicon, install `openssl-dbg` from the same OpenSSL build as the rootfs's `libcrypto3` and `libssl3`.

```sh
ELFRUN_ALPINE_PYTHON_PROFILE=1 sh runtime/build.sh "$build_dir" "$rootfs"
"$build_dir/elfrun" run --rootfs "$rootfs" /usr/bin/python3 -c 'print(40+2)'
"$build_dir/elfrun" run --rootfs "$rootfs" /usr/bin/python3 /app/main.py
```

On Windows, build with `--alpine-rootfs` and `--python3`. The build packages the selected rootfs's regular files into `python-rootfs.bin`. Add scripts before packing and pass their guest paths to Python. Windows reports directories inferred from the packaged files.

```powershell
python runtime/windows/build.py work/windows-runtime --alpine-rootfs "$rootfs" --python3
.\work\windows-runtime\elfrun.exe run --rootfs .\work\windows-runtime\python-rootfs.bin --interp /lib/ld-musl-x86_64.so.1 "$rootfs\lib\ld-musl-x86_64.so.1" --argv0 /usr/bin/python3 "$rootfs\usr\bin\python3.12" -c 'print(40+2)'
```

Guest script and standard-library files are read-only. Native extensions come from the rootfs used to generate the profile, and a rebuild is required when adding extensions or updating their binaries. [Python regression commands](../tests/elf-runtime/README.md#alpine-python3)

## Alpine CLI tools

Install the original `ripgrep`, `vim` and `tmux` packages in the matching Alpine 3.21.3 rootfs. Build with `ELFRUN_ALPINE_CLI_PROFILE=1` on macOS or with `--alpine-rootfs` and `--cli-tools` on Windows. The Windows build packages the rootfs as `cli-rootfs.bin`.

ripgrep uses zero-time FD readiness checks and replaces pages inside its own private anonymous mappings for allocator arenas. The workers check the complete range before accepting a fixed replacement. Windows also uses a waitable timer for relative guest sleeps. [Windows timer API](https://learn.microsoft.com/en-us/windows/win32/api/synchapi/nf-synchapi-setwaitabletimer)

The Vim regression edits a buffer in Ex mode with the rootfs mounted read-only. The tmux version probe runs on the workers. The original Alpine tmux passes the detached two-pane test on Linux and in the macOS runtime instance. The test creates a server, opens two panes, reads each pane's output with `capture-pane` and shuts down the server. [CLI regressions](../tests/elf-runtime/README.md#alpine-cli-工具) · [tmux server source](https://github.com/tmux/tmux/blob/3.5a/server.c) · [tmux pane spawning source](https://github.com/tmux/tmux/blob/3.5a/spawn.c)

Guest `mprotect(RWX)` keeps ordinary writable bytes at the Linux address. On execution, the worker translates the page into its existing `MAP_JIT` arena. Translated address formation, literal loads and call link registers use the guest address. Local control flow can remain in the executable shadow. On entry to a guest page the worker compares its source bytes and publishes a new immutable generation when they change. Older generations stay in the arena for the lifetime of the guest image. The worker retains the App Sandbox and its existing JIT entitlement.

When an anonymous code page is `RX`, the worker can publish its entry in an atomic lookup table. An indirect call from ELF text links on its first valid admission. Indirect branches from a sealed generated page can use the same table. The gate checks the original page address and restores registers before entering its executable shadow. Mapping changes and `MADV_DONTNEED` remove the published entry before changing the source page. A thread that already took the old entry can finish in its immutable shadow. A writable source, an unknown address, or a lookup collision uses normal admission.

### Lightweight Linux syscall entry

AArch64 sites that load a supported constant into `x8` immediately before `svc #0` can branch to a nearby veneer. It handles `getpid`, `getuid`, `geteuid`, `getgid`, and `getegid` without entering the signal handler. It checks `x8` at runtime and restores caller state before using the existing signal dispatcher for other values. The cached PID is refreshed in the child after fork. `ELFRUN_SYSCALL_STATS=1` counts signal dispatches without logging each syscall.

## Freestanding static PIE

The macOS worker also exercises a bounded JIT profile through its ordinary ELF entry point. A freestanding AArch64 ELF maps one shared backing object twice, writes code through the guest RW address, and calls it through the guest RX address. The worker tracks 4 KiB code generations inside a 16 KiB host mapping and keeps retired slots live until all active calls return. AArch64 call veneers use the published version directly on a cache hit. The [ELF JIT tests](../tests/elf-runtime/README.md#真实-linux-elf-的-jit-失效和执行租约) cover store decoding, publication across guest threads, and the number and cost of execute faults.

The standalone profile supports PIEs without guest TLS or `x18` dependencies, with one executable `PT_LOAD` and load segments that occupy disjoint Darwin pages. The fixture keeps instructions and data in distinct segments. The host page size is the guest page size for this profile as well.

From the workspace root on Apple Silicon, build the launcher and its ad-hoc signed worker with Xcode Command Line Tools. Keep them together in the build directory. Use a directory under `/private/tmp` for local testing so macOS can initialize the worker sandbox.

```sh
build_dir=$(mktemp -d /private/tmp/elf-runtime.XXXXXX)
sh runtime/build.sh "$build_dir"
"$build_dir/elfrun" run /path/to/aarch64-static-pie.elf argument
```

To build a compatible fixture from the test suite, use Clang and an ELF linker. The example uses `rust-lld` from the local Rust toolchain.

```sh
fixture=tests/elf-runtime/fixtures/static_entry_aarch64.S
lld="$(rustc --print sysroot)/lib/rustlib/aarch64-apple-darwin/bin/rust-lld"
xcrun clang --target=aarch64-linux-gnu -c "$fixture" -o "$build_dir/static.o"
"$lld" -flavor gnu -pie --no-dynamic-linker -z max-page-size=16384 \
  "$build_dir/static.o" -o "$build_dir/static.elf"
"$build_dir/elfrun" run "$build_dir/static.elf" ok
```

The fixture prints `static entry ok` and exits with status `23`. The suite checks this result, a bad argument, and the App Sandbox and descriptor allowlist with independent positive controls.

```sh
python3 tests/elf-runtime/suite.py --backend macos-runtime --control-dir work
```
