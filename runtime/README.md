# Linux ELF runtime

The Apple Silicon macOS worker runs AArch64 Linux code through its shadow translation engine inside an App Sandbox. It can start freestanding static PIEs and the original BusyBox and musl from the Alpine 3.21.3 AArch64 minirootfs. The launcher holds the selected root directory and serves read-only file operations over an inherited channel. The worker receives read-only file descriptors and serialized directory listings. The signed worker uses ordinary macOS process and memory APIs.

- `core/task/elf.c` validates the ELF and builds a load plan in guest addresses.
- `core/syscall.c` dispatches Linux AArch64 and x86-64 syscalls; `core/task/program.c` builds the guest stack and auxiliary vector.
- `core/fd/fd_table.c` owns guest descriptor numbers, close-on-exec flags and reference-counted open file descriptions. Each resource provider supplies the operation that releases its backing resource.
- The layout (refactor/19-layout.md): `core/` is Linux's semantics, `abi/` the guest ABIs, `arch/` the translators, `engine/shadow/` the shadow engines (`x86_64.c`, `aarch64.c`) with their host primitives behind a table of callbacks, `host/<os>/` everything that depends on a host (`posix/`, `linux/`, `darwin/`, `win32/`), and `worker/` one file per worker build that assembles a guest process. `tools/check_layout.sh` (check A) checks which directory may include which. `sources.txt` lists every compilation unit by section and every program by target.
- `worker/linux_x86_64.c` with `host/linux/` is the Linux x86-64 worker (below), built by `tools/build_linux.sh`.
- `host/darwin/` provides the launcher and rootfs broker, worker sandbox, native mapping and code publication, ARM64 trap and resume paths, and the Darwin implementation of guest file and process operations; `worker/darwin_aarch64.c` is the macOS worker, and `worker/ios_aarch64.c` the iOS one (a static library an app links; compiled only), the same Darwin host with what the host lets it do decided at run time (`host/darwin/host_abilities.h`, refactor/06-hosts.md section 6.4).
- `host/win32/` provides the Windows launcher, AppContainer sandbox and host services; `worker/win32_x86_64.c` and `worker/win32_aarch64.c` are the x86-64 and ARM64 workers.
- `cli/` is the `vmia` command for macOS. `images.c` manages images, `instances.c` manages runs and instances, `runtime_locate.c` locates or builds runtime workers including the native Rosetta worker, and `gui.c` manages terminals and displays. `vmia.c` provides the entry point and common helpers.
- `embed/js/` loads `vmia.wasm` (the WebAssembly worker, `worker/wasm_x86_64.c` with `host/wasm/`, built by `tools/build_wasm.sh`) in a JavaScript host: `vmia.mjs` gives it the few WASI calls it imports, hands it a root file system pack and runs the instance a step at a time from the event loop; `node.mjs` is the command line for Node ([refactor/34-wasm.md](refactor/34-wasm.md), section 13.1).
- `display/` holds the host-side display stack of the `vmia` command: the Wayland compositor (`wayland.c`), the display interface it draws through (`display_hal.h`), and its Cocoa implementation (`display_cocoa.m`). It is not part of any worker.
- The independent [ELF runtime suite](../tests/elf-runtime/README.md) contains the fixtures and adapters for all backends.

The packaged desktop and native Linux checkpoint builds use the [compatibility runtime](legacy/README.md) and its [regression suite](../tests/legacy/elf-runtime/README.md).

## Experimental Darwin boot on Apple Silicon

```sh
elfrun boot-darwin --rootfs /path/to/macos-rootfs
```

Pass a mounted macOS root with its matching dyld cache and system files. On the validation Mac, `/` selects its installed macOS root. The launcher mounts the root read-only, creates a temporary upper layer, and loads the supplied root's original `/sbin/launchd` as PID 1 in the VMIA core. Ctrl+C stops the instance and removes its temporary layer.

To reuse warm guest state (such as `securityd` MDS databases, `opendirectoryd` local nodes, and `authd` state) across boots, point `ELFRUN_ROOT_UPPER` at a persistent host directory. The launcher keeps existing files in place and leaves the directory on exit.

```sh
ELFRUN_ROOT_UPPER=/path/to/upper elfrun boot-darwin --rootfs /path/to/macos-rootfs
```

### Apple Silicon translation cache trade-offs

The shadow engine's cross-process cache index ([engine/shadow/share.c](engine/shadow/share.c)) and on-disk persistence ([engine/shadow/share_cache.c](engine/shadow/share_cache.c)) are platform-independent. On Apple Silicon macOS, however, `MAP_JIT` mappings are enforced as per-thread W^X by hardware APRR and cannot be shared across processes as common physical pages. This leaves two host-backend strategies, both confined entirely to `host/darwin/` with no impact on Linux or Windows portability:

| Aspect | Route A: Dual-mapped RX + RW alias (`host/darwin/shadow_share.c`) | Route B: Pure `MAP_JIT` + `share_cache` |
| --- | --- | --- |
| **On-disk cache persistence** | **Supported.** `share_cache` reads cached machine code as plain data into the RW alias; it does not `mmap(PROT_EXEC)` unsigned files. | **Supported.** `share_cache` reads cached machine code into each process's `MAP_JIT` pool under `pthread_jit_write_protect_np`. |
| **Live cross-process sharing** | **Supported.** All workers in an instance share one set of physical code pages with zero copy. | **Not supported.** `MAP_JIT` pages are private to each worker process; reuse across processes happens via disk cache on launch. |
| **Memory footprint** | **Low** (1 physical copy shared across all guest daemons). | **Higher** (1 private copy per worker process). |
| **W^X security** | **Weaker.** Keeps a live host RW alias to executable pages (isolated from the guest by `ELFRUN_WINDOW`, but a broader host attack surface). | **Stronger.** Hardware APRR enforces W^X per thread with no persistent RW alias. |
| **Distribution & signing** | Works with local ad-hoc signing. Hardened Runtime / Developer ID notarization requires `com.apple.security.cs.allow-unsigned-executable-memory`; disallowed on the Mac App Store and iOS. | Requires only `com.apple.security.cs.allow-jit`, which is standard for Hardened Runtime and Developer ID notarization. |

In short, Route A optimizes multi-daemon memory footprint and live cross-process reuse at the expense of hardware W^X and stricter distribution entitlements, whereas Route B keeps Apple's standard `allow-jit` security model at the expense of per-process code duplication. Both routes support on-disk translation caching without external compilers or shell hooks.

Select the mode at runtime with `ELFRUN_SHADOW_SHARE` (`auto` / `1` default: try Route A, automatically fall back to Route B via `csops` if Hardened Runtime lacks `allow-unsigned-executable-memory`; `dual` to force Route A; `jit` to force Route B; `0` to disable) and enable on-disk persistence with `ELFRUN_CACHE_DIR=/path/to/cache`. To sign the local worker bundle with `allow-unsigned-executable-memory` for Route A, build with `ELFRUN_BUILD_SHARED_CODE=1 sh runtime/build.sh BUILD_DIR`.

To view the virtual display, start the instance with a control socket. Run the viewer in another terminal.

```sh
elfrun boot-darwin --rootfs /path/to/macos-rootfs --instance /path/to/control.sock
vmia display /path/to/control.sock
```

The host window appears after the first guest frame. Closing it disconnects the viewer. Use `elfrun instance-stop /path/to/control.sock` to shut down the instance.

Use `ELFRUN_TRACE=1` to trace guest system calls and child program loads. On the installed macOS root, `com.apple.nfsconf` ran the original `/sbin/mount_nfs configupdate` and exited successfully. The original `syslogd` activated `com.apple.system.logger`. The original `dirhelper` daemon registers with guest `launchd` after setting up activity tracking in the VMIA process table.

On macOS build `25A362` the boot smoke test checks that the original Mach-O `launchd` starts as guest PID 1 and launches `com.apple.xpc.smd` from the same root.

```sh
sh tests/elf-runtime/darwin_abi_smoke.sh /absolute/path/to/elfrun work/darwin-boot boot-darwin /path/to/macos-rootfs
```

Each boot starts with an empty `/private/var/folders` in the upper layer. On the installed macOS root, the original `dirhelper` creates the boot user's cache tree with its `folders` storage label and `SF_NOUNLINK` flags. The macOS launcher verifies the Apple signatures of `dirhelper` and dyld and supplies their digests to the core. The core matches the actual executable and interpreter loaded from the read-only root and limits label assignment to descendants of `/private/var/folders`. The protection prevents guest deletion, renaming or replacement of the marked directories.

Guest `launchd` loads the original WindowServer service definition. On macOS build `25A362`, the core can install compiled profiles that restrict Mach lookup and registration by name and file changes by path. The core supplies the `mach-lookup` and `mach-register` decisions for guest `launchd` through `sandbox_check`, including a guest PID generation check for audit-token queries. The common VFS enforces `file-write-create` before creating entries, `file-write-flags` on the retained directory, and `file-write-unlink` before removing or replacing entries. Process policies survive `fork` and `exec`, including a transition from a Darwin Mach-O to a Linux ELF.

Darwin's numeric and named sysctl calls share the same guest controls. Mutating `kern.hostname` or `hw.mempath` requires both guest privileges and an allowed `sysctl-write` rule for the resolved name. The `sandbox-sysctl` smoke test verifies the write policy through both syscall forms and checks the resulting values. Profiles may deny `dynamic-code-generation` because guest `MAP_JIT` mappings are unavailable.

The shared process table enforces the guest's `signal` rules whenever a guest sends a signal or probes a target with signal zero. It distinguishes a direct child from other processes, and self-signals remain allowed as on Darwin. The `sandbox-files` smoke test exercises this from the original Darwin library and after replacing a Mach-O with a Linux ELF.

The VFS enforces `file-write-data` when opening an existing file for writing, truncating it by path, or checking `W_OK`. A process may still use a writable descriptor it acquired before installing the policy, including for `ftruncate` and shared mappings. When the policy authorizes only creation, the VFS requires an atomic exclusive create. When the policy authorizes only opening an existing file, the VFS removes `O_CREAT` before opening it.

The VFS checks `file-write-mode`, `file-write-owner` and `file-write-times` when changing permissions, ownership or access and modification timestamps. Descriptor-based changes check the retained file's current guest path. A restriction requiring a path denies a descriptor that no longer has a stable name.

The core translates Darwin's supported descriptor and terminal `ioctl` commands into the shared FD operations. Device controls such as setting terminal geometry use the descriptor's guest path for `file-ioctl`. The root volume status query via `fsctl` or `ffsctl` checks `system-fsctl` by command group and number before asking the rootfs adapter.

The core checks `file-map-executable` when a file is first mapped with execute permission and when mapping the dyld shared cache. Original dyld can query the same rule by path to report a denied mapping. The `sandbox-mmap` smoke test loads an Apple-signed library from the rootfs, calls an exported function, and verifies that dyld reports a Sandbox denial for a second library.

Darwin `getxattr` and `fgetxattr` use the common VFS check for `file-read-xattr`. The macOS rootfs broker reads the value by open descriptor after the core authorizes the operation. A path lookup may follow a symlink to the target or select the symlink itself. Listing attribute names and resource-fork reads with a nonzero offset remain unsupported on the macOS rootfs adapter.

The shared exec loader checks `process-exec` on the initial executable and `process-exec-interpreter` on each shebang interpreter. It resolves these checks against the retained open file and preserves the profile across exec. Profiles that request a sandbox transition at exec remain unsupported.

Path decisions support literal, prefix and subpath patterns with ASCII case folding. The matcher supports long alternatives, fixed-width byte classes and groups that combine anchored and unanchored alternatives. The public Darwin guest evaluates `system-attribute apple-internal` as false. Creation decisions also use the vnode type. A rename or hard link with a pathname source requires the destination rule to allow every supported type because the filesystem may see a different source entry at commit. The core rejects profiles with restrictions outside the operation hooks it supports. The original WindowServer profile still needs additional file, device, and process policy hooks. Guest WindowServer startup and GUI are pending.

Apple's original IOKit framework and `ioreg` can query the VMIA device registry through guest Mach rights. The registry publishes `IOService` and `IODeviceTree` planes. Clients can look up paths, match by provider class or published resource name, traverse the registry, and read binary property snapshots. The original `IOMobileFramebuffer` framework discovers one guest display through the device tree and the initial matching notification, opens its user client, and reads its 1280 by 720 pixel size. It can submit one full-screen BGRA layer from an IOSurface. VMIA copies the pixels into the instance's scanout buffer before completing the swap. The submitting process can read the frame back into a separate IOSurface. The macOS viewer presents the scanout through the existing Cocoa display adapter. Guest input is pending.

The registry also publishes `IOSurfaceRoot`. The original IOSurface framework finds it by service name, opens a VMIA-managed Mach connection and queries dimension limits, row stride and alignment. The core applies the guest's `iokit-open-user-client` rules to the client and service class hierarchies. Inside a VMIA instance, `IOSurfaceCreate` can allocate a packed pixel buffer and a control page through the core VM. The core handles the framework's lock, unlock and release traps. `IOSurfaceCreateMachPort` exports a guest send right and `IOSurfaceLookupFromMachPort` maps the same VMIA backing in the receiving process. The Mach queue retains the backing while the right is in transit. The `iokit` smoke test checks pixel and seed changes in two original framework clients, release after the guest replaces a page at the buffer address, and import after the creating process releases its references. Multi-plane surfaces are pending.

Darwin's named POSIX shared memory uses the instance's tmpfs objects and FD table. Names are distinct from filesystem paths. The core checks the guest's Sandbox rules on creation, reopening, sizing, mapping and removal. The `shm` smoke test shares a mapping across a Darwin fork and exec and checks the rules for the name used by WindowServer's watchdog. Checkpointing Darwin shared-memory objects is pending.

## Native macOS x86-64 worker

`darwin-x86_64` is the macOS x86-64 host platform for Linux x86-64 guests. It shares the Linux ELF planner, initial stack, guest ABI, syscall dispatcher and x86-64 shadow engine with the other x86-64 workers, and the macOS kernel layer (`host/darwin/darwin_guest.c`) with the AArch64 worker: each of its processes is one of an instance, whose launcher holds the guest's host directories. The Darwin adapter supplies guest mappings, executable code banks, pthread thread state and the host vector-state probe. On Apple Silicon, Rosetta runs the x86-64 worker as a macOS process.

```sh
sh runtime/build_rosetta_macos.sh dist/elfrun
dist/elfrun run --rootfs "$root" /program.elf arg
dist/elfrun run --bind-rw "$PWD" /work --rootfs-rw "$root" /bin/busybox ls /work
```

The build produces the macOS launcher (`dist/elfrun`, arm64) and next to it the x86-64 worker it runs (`dist/elfrun-worker`), both ad-hoc signed. Every run is an instance of its own over the root directory (`--rootfs`, or `--rootfs-rw` to let the guest change it), with one more host directory at a guest path where `--bind-ro` or `--bind-rw` says. Execution requires Rosetta and uses no VM, Docker, or runtime extraction.

The worker starts static x86-64 ELFs and dynamically linked ELFs with a loader from the Linux rootfs. It mounts Linux `/proc`, `/dev` and `/sys`. A successful single-threaded `execve` replaces the program, updates `/proc/self/exe` and keeps the process ID.

Run Alpine's 64-bit Wine from the `alpine-x64` image:

```sh
sh runtime/macos/build_cli.sh ./vmia
./vmia run --platform linux/amd64 alpine-x64 wine64 cmd.exe /c ver
```

The CLI gives each run a writable copy of the rootfs. With `elfrun run`, use `--rootfs ROOT /path/in/guest` for a read-only root or `--rootfs-rw ROOT /path/in/guest` for a writable one. The x86-64 worker runs trusted guests with the invoking user's permissions. A process that switches to 32-bit x86 compatibility mode exits with a diagnostic.

On macOS, `--gui` connects a foreground AMD64 guest to the same Cocoa Wayland compositor as an ARM64 guest. With the Wine Wayland driver in `alpine-x64`, Wine's windows carry their own titles, dimensions, and Win32 decorations. Mount a persistent home directory to keep the Wine registry and prefix between runs.

```sh
wine_home=$(mktemp -d)
./vmia run --platform linux/amd64 -v "$wine_home:/root:rw" alpine-x64 \
  wine64 reg add 'HKCU\Software\Wine\Drivers' /v Graphics /d wayland /f
VMIA_NO_XWAYLAND=1 ./vmia run --platform linux/amd64 --gui -v "$wine_home:/root:rw" alpine-x64 \
  wine64 /usr/lib/wine/x86_64-windows/winemine.exe
```

For Wine 9.17, add `VMIA_WINE_LEGACY_POPUPS=1` to the host environment of the GUI command. This Wine driver sends menus as untitled top-level surfaces. The compositor can place a smaller window from the same app next to the click that opened it. Wayland clients that send `xdg_popup` with a parent and positioner use the placement they requested.

For guest-decorated Wine windows, Wine initiates any resize gesture through `xdg_toplevel.resize`. Cocoa uses the Wayland client's committed size limits during a drag and follows Wine's own size changes, such as a difficulty change in WineMine.

On macOS, Cmd+M and the Wayland `xdg_toplevel.set_minimized` request minimize the Cocoa window. Restore it from the Dock. The Wine 9.17 Wayland driver can render a collapsed title strip for a Win32 minimize without making a Wayland minimize request. Cmd+M is available in those sessions.

Images with Xwayland can also run X11 applications. The Xwayland desktop has a single Cocoa window.

Run the native smoke test with `sh tests/elf-runtime/rosetta_smoke.sh`. It checks that thread-directed real-time signals reach running code and interrupt a futex wait, including delivery to a specific thread in a forked worker. Set `ELFRUN_ELF_LD` to the path of an ELF-capable LLD if `ld.lld` is outside `PATH`. Pass an x86-64 static PIE build of `tests/elf-runtime/fixtures/rosetta_libc.c` as an argument to also test libc startup, file-backed mmap and the read-only root.

Run `python3 tests/elf-runtime/macos_x64_wine.py /path/to/elfrun ~/.vmia/images/alpine-x64` to check dynamic ELF startup, `/proc/self/exe`, `execve`, local hostname lookup and 64-bit Wine. The worker supplies its generated `/etc/hosts` if the image has a missing or empty hosts file. Use `--check hosts` for the hostname cases. The Wine cold-start case fails if Wine reports a boot or service response timeout.

Add `--vmia /path/to/vmia` to time the foreground CLI with a clean image and its default Wine prefix. This measurement includes creating and removing the writable rootfs layer. Use `--check cmd` for the plain cold-start command or `--check eventlog` to verify EventLog answers during cold startup and reports running.

Run `sh tests/elf-runtime/macos_arch_smoke.sh` to test both Linux guest architectures on Apple Silicon in one run.

## Host-backed Linux ABI

The runtime targets trusted Linux applications on general-purpose hosts. Linux defines the contract seen by the ELF. Share the syscall ABI, guest file descriptor semantics, and loader across platforms. Use native host resources for the implementation. On Linux, matching-architecture applications can use the kernel's ELF loader and syscalls directly, including its vDSO. The implemented compatibility workers are the macOS and Windows ones (`worker/darwin_aarch64.c`, `worker/win32_*.c`).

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
    A["Linux ELF"] --> P["Execution backend<br/>translation, traps, context, address space"]
    A --> N["Linux native execution and ABI reference"]
    P --> L["Linux syscall ABI<br/>arm64 / x86-64"]
    L --> K["Linux resource model<br/>tasks, FD table, open file descriptions"]
    K --> R["Host providers<br/>rootfs, pipes, sockets, clocks"]
    R --> H["Darwin / Win32"]
```

Changes to trap entry, context switching and code publication belong in the execution backend. Linux register arguments, structures and return values belong in the ABI adapter. The common resource layer owns guest identity and lifetime. A provider receives a validated request and releases its backing object when its open file description dies. gVisor's `FDTable`, `FileDescription`, and address-family providers are concrete examples of these contracts. [gVisor FD table](https://github.com/google/gvisor/blob/5b3efba64e90f2845228f40020347220c527f9e8/pkg/sentry/kernel/fd_table.go) · [gVisor file descriptions](https://github.com/google/gvisor/blob/5b3efba64e90f2845228f40020347220c527f9e8/pkg/sentry/vfs/file_description.go) · [gVisor socket providers](https://github.com/google/gvisor/blob/5b3efba64e90f2845228f40020347220c527f9e8/pkg/sentry/socket/socket.go)

The FD layer uses one `GuestFileDescription` per open. An FD slot contains a reference to it and its own `FD_CLOEXEC` bit. `dup` shares the description and with it the backing offset and status flags. A blocking operation takes a reference before releasing the worker locks. The FD slot can be reused while that operation still owns the original description. `core/fd/file_io.c` stages buffers for native streams and TCP and validates the guest destination again after the locks are restored. The final reference removes epoll interests before closing the backing resource. [Linux close semantics](https://www.man7.org/linux/man-pages/man2/close.2.html) · [Linux epoll identity](https://www.man7.org/linux/man-pages/man7/epoll.7.html)

### Execution engines on macOS

Every guest runs through the shadow engine: guest code pages are data to the host, and each page is translated into a shadow bank and run from there (`fixed_native.c` with `arch/aarch64/`). The image keeps its guest addresses; a 4 GiB reservation backs low fixed addresses. Guest JIT code is caught by write watches on its pages. Code translated from a shared mapping can change through another mapping of the same object (a JIT that writes through an RW alias and runs the RX alias): while the engine holds such code, writable shared mappings are read-only on the host, and a write to one drops the shared code.

In-place execution has been removed on every host ([refactor/01-engines.md](refactor/01-engines.md)). The former Unicorn backend for fixed-address ELF and its load-time AOT are archived in [archive/exec-legacy](../archive/exec-legacy/README.md).

### UDP, DNS and the Claude Code installer on macOS
The guest reaches the network directly by default, on every host. `--egress` changes that (`vmia run` on Linux and Windows; the macOS workers still read `ELFRUN_EGRESS`): `deny` for no network, `socks5://HOST:PORT` to route external TCP and UDP through SOCKS5, or `http://HOST:PORT` to route TCP through an HTTP proxy's `CONNECT` (UDP then has no route). On macOS, `VMIA_PROXY=socks5h://127.0.0.1:1080` is the desktop app's name for the same setting. Through a proxy, the default DNS rules synthesize fake IP addresses for hostnames and send the names to the proxy. A failed proxy connection returns an error to the guest. Guest loopback and Unix sockets stay local. [Network design](refactor/10-network.md)


The network-enabled worker uses Darwin IPv4 and IPv6 UDP sockets. The Linux FD layer preserves the datagram boundary, source address and truncation semantics, and passes socket readiness to the same poll and epoll providers. Guest resolvers read the rootfs's `/etc/resolv.conf`. Use nameservers the host can reach. The live regression copies an explicit resolver configuration into a disposable rootfs.

With an Alpine 3.21.3 ARM64 rootfs containing Bash, curl and CA certificates, build and start an instance. The worker is always signed with the sandbox network entitlements.

```sh
sh runtime/build.sh "$build"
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

### Host serial ports on macOS ARM64

`elfrun serial-list` enumerates IOKit callout ports. For USB-backed ports it reports the vendor and product IDs and the serial number when available. The host driver exposes the serial stream and the instance supervisor authorizes individual ports. The `--serial` option can be repeated.

```sh
"$build/elfrun" serial-list
"$build/elfrun" instance --rootfs "$rootfs" --serial /dev/cu.usbmodem123 /dev/ttyACM0 "$control"
# In another terminal, open the mapped port from a Linux ELF.
"$build/elfrun" run --instance "$control" /usr/bin/my-serial-app /dev/ttyACM0
```

The common devfs publishes the selected `/dev/ttyUSB0`–`ttyUSB31` and `/dev/ttyACM0`–`ttyACM31` nodes. Each open asks the instance broker for a host handle and enters the standard open-file-description lifecycle. The worker uses that handle for stream I/O and readiness. The broker opens the port without waiting for carrier and applies the requested blocking mode to subsequent I/O. It applies Linux termios and serial controls supported by the host driver. Authorization binds to the current IOKit device instance. Restart the runtime instance with an explicit mapping after unplugging and reconnecting a USB serial adapter.

Linux uses the same guest ABI and test ELF against the native tty driver as a reference.

### Host serial ports on Windows

`vmia run --serial COM7 /dev/ttyUSB0 --root ROOT /app /dev/ttyUSB0` authorizes one host COM port for the guest instance. Repeat `--serial` to attach more ports. The broker opens the authorized Win32 communications handle and duplicates it into the worker. The shared devfs publishes the guest node and the Windows FD layer handles overlapped I/O, `poll`, `epoll` and raw termios. The Win32 port stays exclusive until the last duplicate handle closes. Guest termios supports standard baud rates, framing and flow control through the host driver, with `VTIME=0` and `VMIN=0` or `1`.

### Simulated USB camera

The simulated capture slot starts empty. On macOS ARM64, use the instance's host control socket to attach or detach it.

```sh
"$build/elfrun" instance-camera "$control" attach
"$build/elfrun" instance-camera "$control" detach
```

On Linux x86-64, `vmia device NAME camera-attach` and `vmia device NAME camera-detach` reach the instance that `vmia run --name NAME` started. Attaching publishes the guest's `/dev/video0` and its sysfs entries, then sends a kernel-subsystem `video4linux` event through netlink. The device exposes V4L2 `read()` capture of generated YUYV frames. A guest's udev service is responsible for processing rules and publishing its own userspace events.

On Windows x86-64 the commands are the same: name the instance and send them from a second terminal.

```powershell
.\vmia.exe run --name camera --root C:\rootfs /camera-client
.\vmia.exe device camera camera-attach
.\vmia.exe device camera camera-detach
```

Unplug the camera before saving a Linux worker snapshot. The record keeps the slot's last generation and retired descriptors. The restored process starts with the slot empty and can still receive subsequent add/remove events on its existing kernel netlink subscription. Reattaching only makes a newly opened camera description usable.

Build [the guest probe](../tests/elf-runtime/fixtures/usb_camera.c) as a static Linux executable for the target and put it at `/probe` in a test rootfs. Run `python3 tests/elf-runtime/usb_camera.py darwin "$build/elfrun" "$rootfs"` for hotplug, or use `linux "$build/vmia" "$rootfs"` for the on-disk snapshot round trip. Defining `VMIA_TEST_LIBUDEV` and linking the probe with libudev also exercises libudev's kernel monitor.

On Apple Silicon, install Alpine's `eudev` into the desktop rootfs at build time and pass that rootfs to `sh runtime/build_macos_app.sh VMIA.app "$alpine_rootfs"`. The builder selects the shared Darwin worker when it finds `/sbin/udevd` and seals both the daemon and its rules into the app. Each graphical launch starts its own daemon before the guest app, with an instance-local `/run/udev` and netlink namespace. The worker and rootfs run directly from the signed bundle. The daemon receives the kernel event, processes the Alpine rules, and publishes to libudev's `udev` channel. The [Qt desktop check](../tests/gui/e2e/README.md#eudev-camera-hotplug) exercises this path with two live instances and simulated cameras.

### Host audio on Windows x86-64

`vmia run --audio` connects an instance's shared `/tmp/.vmia-audio` FIFOs to the Windows default playback and capture devices through the launcher. Playback is stereo and capture is mono. Both use signed 16-bit PCM at 48 kHz. The launcher opens the microphone while the guest audio service publishes its recording marker. A packed rootfs keeps the guest's audio FIFOs in the runtime's shared tmpfs.

Start the instance with `--audio --name audio` to switch both endpoints from a second terminal.

```powershell
.\vmia.exe device audio audio-detach
.\vmia.exe device audio audio-attach
```

While detached, the launcher closes both WinMM endpoints, discards playback at its normal rate, and provides timed silence to active microphone streams. Reattaching lets the launcher reopen the selected endpoints as the guest needs them. The guest PulseAudio connections stay open across both commands.

Use `vmia device list` to list the active Windows playback and capture endpoints, their IDs, and the defaults. Use the ID from the corresponding row to change one direction in a running instance. Pass `default` to return that direction to the system default. A selected endpoint remains selected across virtual detach and attach.

```powershell
.\vmia.exe device list
.\vmia.exe device audio audio-select output "$speakerId"
.\vmia.exe device audio audio-select input "$microphoneId"
```

The launcher opens the replacement device before releasing the current one. It keeps the guest's PulseAudio connections open through the switch. If Windows cannot open the requested endpoint, the current route keeps running.

To verify selection under CrossOver, run the audio regression below with `--select-output` and `--select-input` set to two available non-default endpoints. IDs and exact display names are accepted by the test.

Install `pulseaudio` and `pulseaudio-utils` in the x86-64 Alpine rootfs before packing it. Install [the guest PulseAudio configuration](legacy/macos/audio/default.pa) at `/etc/vmia/audio.pa` and [the service script](legacy/macos/audio/service.sh) at `/usr/libexec/vmia-audio-service`. In the guest entry script, give PulseAudio a writable home, create its runtime directory, and start the service before launching the app.

```sh
mkdir -m 700 -p /tmp/.vmia-audio
export PULSE_SERVER=unix:/tmp/.vmia-audio/native
/bin/sh /usr/libexec/vmia-audio-service &
audio_service=$!
while [ ! -f /tmp/.vmia-audio/ready ]; do
    kill -0 "$audio_service" || exit 1
    sleep 0.05
done
```

For the CrossOver regression, build with `runtime/tools/build_windows.sh --engine-test` and compile the camera fixture as a static PIE. Launch it with `tests/elf-runtime/usb_camera.py windows`, passing `--wine` and `--bottle`. For the combined test, compile `usb_camera.c` with `-Dmain=camera_main`, link it with [usb_camera_audio.c](../tests/elf-runtime/fixtures/usb_camera_audio.c) and `-pthread` as `ROOTFS/probe`, then add `--audio` to the regression command. The probe checks for non-silent host microphone data before, during and after the camera unplug, and the launcher reports completed WinMM playback bytes.

The [audio hotplug regression](../tests/elf-runtime/windows_audio_hotplug.py) uses `gst-launch-1.0` with the `coreelements`, `audiotestsrc`, and `pulseaudio` plugins. Install Alpine's `gstreamer-tools`, `gst-plugins-base`, and `gst-plugins-good` packages in the test rootfs. Link the three plugins into `/usr/lib/vmia-gst-probe` inside the rootfs before packing it. The regression checks silent capture and discarded playback while detached, then verifies live capture, host playback, and the original process and PulseAudio stream identities after reattachment.

```sh
python3 tests/elf-runtime/windows_audio_hotplug.py "$windows_worker" "$rootfs_pack" \
  --wine "$crossover_wine" --bottle "$crossover_bottle" --out work/windows-audio-hotplug
```

Pass `--select-output` and `--select-input` with non-default endpoint IDs or exact names to exercise switching with the same GStreamer pipeline. The test also checks that an unknown ID is rejected.

### macOS desktop checkpoints

The Darwin worker saves guest threads, memory and descriptors using the core snapshot format. A desktop restore starts a fresh Cocoa compositor. Qt 6.8 reopens its Wayland connection. On GTK 3 builds with the checkpoint module, the GTK main thread parks before capture, then moves the existing windows to the new Wayland display after the restored services are ready. VMIA restarts PulseAudio after restore. Stop playback and recording before requesting a snapshot so the audio client can commit its work.

Build the GTK module for the bundled Alpine ARM64 guest and pass it to the app builder. Use a rootfs with GTK 3, eudev and PulseAudio for the desktop audio path.

```sh
zig cc -target aarch64-linux-musl -fPIC -shared -O2 -Wl,-z,max-page-size=16384 \
  runtime/legacy/gui/gtk_checkpoint/module.c -o work/libgtk-checkpoint.so
VMIA_GTK_CHECKPOINT_MODULE=work/libgtk-checkpoint.so \
  sh runtime/build_macos_app.sh work/VMIA.app ALPINE_ARM64_ROOTFS

work/VMIA.app/Contents/MacOS/vmia shell --checkpoint /path/to/desktop.vmiasnap /usr/bin/audacity
kill -USR2 VMIA_PID
open -a work/VMIA.app /path/to/desktop.vmiasnap
```

Use the same signed bundle and VMIA home for both launches. A `.vmiasnap` file can also be opened in Finder. The host launcher receives and publishes the data file after the worker finishes writing the snapshot. VMIA takes the checkpoint after the simulated camera is detached and restores the application's existing libudev subscription. The desktop checkpoint supports one multithreaded PIE guest application using software Wayland. System V shared memory and semaphores are saved with it. Live GPU sessions, tray helpers, System V message queues and arbitrary guest process groups are outside this path. The [camera regression](../tests/gui/e2e/README.md#eudev-camera-cold-restore) tests application input and camera capture after a complete VMIA exit.

### Linux vDSO

The common ELF builder publishes a versioned RX image through `AT_SYSINFO_EHDR` on each launch and `execve`. The ARM64 image exports `__kernel_clock_gettime`, `__kernel_clock_getres`, `__kernel_gettimeofday` and `__kernel_rt_sigreturn` under `LINUX_2.6.39`. The x86-64 image exports the corresponding clock functions and `__vdso_time` under `LINUX_2.6`. The clock exports enter the same Linux clock adapter as the raw syscalls. A fast clock can use a host-specific entry or a read-only calibration page, with the syscall route available for unsupported clocks. gVisor maps such a parameter page and publishes calibrated clock values using a sequence counter. [Linux vDSO ABI](https://www.kernel.org/doc/html/latest/admin-guide/abi-stable.html#vdso) · [Linux ARM64 exports](https://github.com/torvalds/linux/blob/master/arch/arm64/kernel/vdso/vdso.lds.S) · [gVisor parameter page](https://github.com/google/gvisor/blob/5b3efba64e90f2845228f40020347220c527f9e8/pkg/sentry/kernel/vdso.go)

## Linux x86-64 host

`worker/linux_x86_64.c`, with `host/linux/`, runs x86-64 Linux programs on an x86-64 Linux host, with the shadow engine (`host/linux/engine.h`), which translates guest code block by block into a code bank as the guest first reaches it, and keeps the guest's code and data at the guest's own addresses. Nothing is translated ahead of time ([refactor/05-engine.md](refactor/05-engine.md), "AOT 退役"); translations are kept between runs under the state directory ([refactor/30-persistent-translations.md](refactor/30-persistent-translations.md)). The build is the `vmia` command itself (`cli/main.c` parses the command line into a `RunSpec`, and the worker starts from it; [refactor/31-cli.md](refactor/31-cli.md)), and the reference for the other hosts: the regression suite and syscall tests run with it in any container and in CI. There is no sandbox, and the guest's standard streams and pipes are host descriptors.

The guest's root is the host directory `--root DIR` names, which its paths, `..` and symbolic links cannot leave (`host/posix/dir_fs.c`). `/proc`, `/dev` and `/sys` are the runtime's own file systems, and every file system call goes through `core/fd/sys_file.c`. Dynamically linked programs run through the interpreter their `PT_INTERP` names, read from that root: the host's own glibc programs with `--root /`, or an unpacked Alpine minirootfs.

Each guest thread is a host thread (`clone` with the flags `pthread_create` passes); its guest tid is the host's. `fork` forks the worker. `vfork` (and `clone(CLONE_VM|CLONE_VFORK)`, as `posix_spawn` uses) runs the child on the parent's thread in the parent's memory until it calls `execve` or exits; only then does the worker fork, and the parent's `vfork` returns. `execve` reads the program through the mount table (`core/task/sys_exec.c`: execute permission, `#!` scripts as Linux runs them, argv and envp copied out), then the worker unmaps the guest, loads the new image (`host/linux/program.c`) and enters it on the same engine. `wait4` and signals to other processes go to the host. So shells run pipelines and external commands, and Python's `subprocess` and `threading` work. Not yet: guest signal handlers, `execve` from a process with more than one thread, epoll ([known defects](refactor/90-known-defects.md#文件系统和动态链接待办根文件系统之后)).

Guest memory lives below the lowest host mapping, so the worker must be a position-independent executable. There is no engine that runs guest instructions directly on the host CPU: it would see them unfiltered, so it could enforce no instruction policy and stop at no safe point. Translation costs nothing measurable on straight-line code. Indirect jumps, calls through pointers and returns check the block their site last went to, then the engine's table, inline and without switching stacks or saving RFLAGS; they remain 1.5 to 2 times slower than on the host ([measurements](refactor/05-engine.md), [what is left](refactor/90-known-defects.md#引擎待办)).

```sh
sh runtime/tools/build_linux.sh "$build"          # static-pie against musl (zig cc, or musl-gcc); CC=cc: glibc
"$build/vmia" run --root / /bin/ls -la                  # a host program, dynamically linked
"$build/vmia" run --root "$rootfs" /bin/busybox ls /    # a program of another root file system
sh tests/linux/run.sh            # builds vmia and the guest programs (needs zig), and runs them
VMIA_TEST_ROOTFS=$rootfs sh tests/linux/run.sh   # also runs programs of an x86-64 root file system
```

The shadow engine is the one the Windows x64 worker uses (`engine/shadow/x86_64.c`, with the translator in `arch/x86_64/`); `host/linux/shadow_x86_64.c` supplies its host primitives. Translated code finds its per-thread state through the GS base, which points to the guest thread's block (`LinuxGuestThread`, the same shape as the Windows TEB at `X86_THREAD_BLOCK_SELF` and `X86_THREAD_BLOCK_STATE`); the FS base stays the host's, and translated code reads the guest's from its thread state. Write watches on writable guest code are `mprotect` plus `SIGSEGV`; `host/linux/memory.c` invalidates translations before every guest `mmap(MAP_FIXED)`, `munmap`, `mprotect`, `mremap` and discarding `madvise`. `--insn-policy` and `--cpu` set the instruction policy and the CPU baseline; the Windows x64 worker takes the same settings (`elfrun run --insn-policy POLICY --cpu=BASELINE`, read by the same `x86_shadow_configure`). There is one engine and nothing to choose: the Windows launcher's `--engine` still accepts `shadow`, and `aot` and `aot-wait` with a warning.

The guest runs as root unless told otherwise: `--user UID[:GID]` (`ELFRUN_USER` for the macOS workers) makes its first process that user, without capabilities, and the owner of the host files that record none. Owners the guest gives host files are kept in their `user.vmia.owner` extended attribute (the `VMIA.OWNER` EA on Windows); core/ makes every permission decision. Set-user-ID and set-group-ID bits count at `execve` only with `--allow-setuid`. See `refactor/15-credentials.md`.

Guest code only ever runs translated: guest memory is never host-executable, instructions that would enter a kernel or change the worker's thread state (`INT n`, `SYSENTER`, far branches, segment loads, FSGSBASE, `WRPKRU`, `XRSTOR`) do what Linux does for a 64-bit process, and code banks are never writable and executable at once. The Linux worker also installs a seccomp filter that kills any 32-bit or x32 system call; `--debug no-seccomp` leaves it out, for debugging only. What this does not cover yet is in `refactor/16-isolation.md`.

`--insn-policy` sets what the engines do with instructions that reveal the host (`arch/x86_64/insn_policy.h`): CPUID, RDTSC, RDTSCP, RDRAND and RDSEED each run as they are, are emulated, or are forbidden and raise `SIGILL`; emulated CPUID applies `cpuid-clear`/`cpuid-set` masks, emulated RDTSC reads monotonic nanoseconds. For example `--insn-policy cpuid=emulate,rdtsc=emulate,rdrand=forbid,cpuid-clear=1:0:ecx:0x80000000`. The translator ends a block at such an instruction and hands it to the engine with every guest register saved, the same safe point as a system call; that is also where a snapshot stops a thread.

A guest fault ends the process with that signal, as Linux does without a handler: guest signal delivery is not implemented yet. The plan for the rest is [refactor/06-hosts.md](refactor/06-hosts.md#63-linux-宿主).

## Windows x86-64 worker

The Windows path uses the same ELF loader, Linux initial stack, and guest memory checks. The worker maps each image with Win32 memory APIs as host data, never host-executable, and runs every guest instruction through the x86-64 shadow engine (`engine/shadow/x86_64.c`, the same engine as the Linux worker). The translator ends a block at `syscall` and rewrites `fs:` accesses to the guest thread's saved FS base. Any x86-64 ELF runs; there is no per-binary build step.

The command is `vmia.exe`, the same `vmia` as on Linux (`cli/`, `refactor/31-cli.md`): `host/win32/launcher.c` turns the `RunSpec` into a worker. The program is a path of the guest. The root is a host directory (`--root DIR[:ro|immutable]`), a rootfs pack (`--root FILE`, whose changes stay in memory unless `--upper DIR` keeps them; `:ro` is the pack alone), or nothing at all (the image `scratch`); `-v HOST:GUEST[:ro]` puts up to eight more host directories in it. The launcher checks the worker's AppContainer token before execution. It passes standard streams and handles for the root and the mounted directories. Everything else the worker starts with is in its options (`host/win32/worker.h`), which the launcher writes into a section the worker can only read: the guest's argv and environment, the working directory, the trace categories, the debugging switches and the guest's identity (`--user UID[:GID]`, `--allow-setuid`; root otherwise, see `refactor/15-credentials.md`). The worker's own Windows environment is empty, and the launcher reads one variable, `VMIA_HOME` (default `%LOCALAPPDATA%\\VMIA`). The launcher is the instance's broker (`host/win32/broker.h`, `refactor/13-broker.md`): it puts the worker in a job object that ends every process of the instance when the launcher ends, reports every process's death to the instance's process table, and imports host handles between them. `--name NAME` gives the instance a named pipe only this user can open and a record `VMIA_HOME\\run\\NAME`; `vmia ps`, `snapshot`, `stop` and `device` find it by them. The launcher answers: it ends the instance itself for `stop`, and hands the first worker the client's connection for the commands that need the guest stopped or the instance's devices (`host/win32/control.h`). `runtime/tools/wine_smoke.sh` runs the guest smoke test with the engine-test build under wine and compares the failures with `tests/windows/smoke_expected_failures.txt`. The AppContainer has the internet client/server and private network client/server capabilities unless `--egress deny`. [AppContainer network isolation](https://learn.microsoft.com/en-us/windows/win32/secauthz/appcontainer-isolation#network-isolation)

With Python, Zig and `ld.lld` on PATH, build and run from the workspace root (`tests/windows/fixtures.py` builds the test fixtures and packs rootfs images with `tools/pack_rootfs.py`, then runs `tools/build_windows.sh` for the worker):

```powershell
python tests/windows/fixtures.py work/windows-runtime
.\work\windows-runtime\vmia.exe run -v .\work\windows-runtime:/t scratch /t/static_entry_x86_64.elf ok
python tests/elf-runtime/suite.py --backend windows-runtime --windows-dir work/windows-runtime
```

The fixture prints `static entry ok` and exits with status `23`. `--engine-test` optionally produces a separate executable for checking execution under CrossOver. On Windows, the sandbox test uses the ordinary launcher to check direct host-file denial in an AppContainer.

`execve` resolves its path in the guest's file system, like the first program. The worker stages the image and its initial stack before committing `execve` in the same guest process. Commit closes close-on-exec descriptors and leaves the other descriptor numbers and resources intact. A failed validation returns to the old image with its descriptors intact.

```powershell
.\work\windows-runtime\vmia.exe run -w /t -v .\work\windows-runtime:/t scratch /t/static_entry_x86_64.elf exec
```

The exec fixture prints `exec image replaced` and exits with status `43`.

The thread fixture covers `ARCH_SET_FS`, `ARCH_GET_FS`, the thread-creating subset of `clone`, `CLONE_SETTLS`, parent and child TID publication, and aligned `FUTEX_WAIT/WAKE` inside one address space. Each guest thread has its own Win32 thread, register context and syscall stack. The fixture uses two distinct TLS blocks and checks both private futex wake and nonprivate clear-child-TID wake.

```powershell
.\work\windows-runtime\vmia.exe run -v .\work\windows-runtime:/t scratch /t/thread_tls_x86_64.elf single
.\work\windows-runtime\vmia.exe run -v .\work\windows-runtime:/t scratch /t/thread_tls_x86_64.elf multi
```

### Original Alpine musl and BusyBox on the Windows worker

Build with the extracted Alpine 3.21.3 x86-64 minirootfs. The worker opens the `PT_INTERP` path in the guest's file system, maps both images, and enters musl with `AT_BASE` and the main ELF's `AT_ENTRY`. With the rootfs the build also builds a four-thread `pthread_create` and `pthread_join` test linked against that same musl. Its anonymous mappings cover guard pages and stack release. Per-thread signal masks are stored and inherited on `clone`.

```powershell
$rootfs = 'C:\alpine\rootfs'
python tests/windows/fixtures.py work/windows-runtime --alpine-rootfs $rootfs
.\work\windows-runtime\vmia.exe run --root $rootfs /bin/busybox uname -m
python tests/elf-runtime/suite.py --backend windows-runtime --windows-dir work/windows-runtime --rootfs $rootfs
```

The program and its interpreter are files of the root. `--root PACK` maps a prebuilt filesystem image instead of a directory (`tools/pack_rootfs.py`), which keeps the symbolic links and modes a Windows directory cannot. The guest's file calls use the pack, and musl maps shared libraries from it; the engine translates them like the program. Guest anonymous code can be published with `mprotect`, and the engine translates it at the same virtual addresses. The worker uses Win32 page reservation, commit and discard APIs for these mappings.

### Original Alpine Node.js on the Windows worker

Install Alpine's `nodejs` 22.23.5 package and its dependencies into the pinned x86-64 rootfs before building with `--nodejs`. The build generates `node-rootfs.bin`. `--engine-test` also builds the executable for CrossOver. CrossOver covers the engine only. The AppContainer denial probe runs through the ordinary launcher on Windows.

```sh
python3 tests/windows/fixtures.py work/windows-runtime --engine-test --nodejs --alpine-rootfs "$rootfs"
python3 tests/elf-runtime/suite.py --backend windows-runtime --windows-dir work/windows-runtime \
  --rootfs "$rootfs" --crossover-wine "$wine" --crossover-bottle "$bottle" \
  --case node.version-x86-64 --case node.eval-x86-64 --case node.v8-jit-x86-64
```

## Alpine rootfs

Use the extracted Alpine 3.21.3 AArch64 minirootfs. The worker reads `PT_INTERP` from the guest executable, resolves it inside the selected rootfs, and enters musl on the shadow engine. Symlinks and `..` resolve inside the chosen root. The current guest supports read-only files and directory listings, `cd`, stdin scripts, fork-style `clone`, `execve`, foreground waits and pipelines.

```sh
rootfs="$PWD/work/mac-linux-smoke/arm64-rootfs"
build_dir=$(mktemp -d /private/tmp/elf-runtime.XXXXXX)
sh runtime/build.sh "$build_dir"
"$build_dir/elfrun" run --rootfs "$rootfs" /bin/sh -c \
  'cat /etc/alpine-release; printf "hello\n" | wc -c'
```

This prints `3.21.3` and `6`. Build with Xcode Command Line Tools and Python 3. Keep the launcher and its signed helper together under `/private/tmp` for local launches.

The worker uses the host's 16 KiB page size. Writable rootfs layers, `apk` inside the worker, job control and general guest signal delivery are future work.

```sh
python3 tests/elf-runtime/suite.py --backend macos-runtime --control-dir work \
  --rootfs "$rootfs"
```

### Linux FD events

`core/fd/fd_events.h` defines the host operations for epoll and eventfd. The common syscall adapter marshals Linux event records for AArch64 and x86-64. Registrations use the guest FD number and borrow the open file description. Its final release removes the associated registrations. A new registration receives a different token so queued events for an old registration cannot be delivered to a reused FD.

On macOS, kqueue watches pipe endpoints and the readiness notifications for eventfd counters. On Windows, condition variables wake eventfd waiters and `PeekNamedPipe` supplies pipe read readiness. Both hosts support level-triggered waits with a null signal mask. A blocking wait leases the queue, releases worker locks and revalidates the guest output buffer after reacquiring them. Linux runs the same regression source against its own syscalls.

An inherited Windows output pipe can retain its blocking host transport when the handle lacks permission to change its wait mode. Pipes created by the worker set their host mode when the guest requests nonblocking writes.

### Host TCP

The worker maps Linux IPv4 and IPv6 TCP sockets onto native sockets. `core/net/socket.c` translates Linux addresses, the supported socket options and errors. Sockets share the guest FD table's open descriptions and close-on-exec handling. Blocking calls retain the socket and stage guest buffers while the worker releases its locks. The socket joins the same `epoll` queue as pipes and eventfd. macOS uses kqueue filters, and Windows polls socket readiness with `WSAPoll` in its existing timed wait. [Microsoft WSAPoll documentation](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-wsapoll)

The macOS worker is signed with both client and server network entitlements, and the Windows AppContainer gets its network capabilities unless the egress setting is `deny`: the same setting decides on every host. The native Windows AppContainer applies its own loopback policy. The compatibility test uses the engine binary under CrossOver. [Apple's App Sandbox network entitlements](https://developer.apple.com/documentation/xcode/configuring-the-macos-app-sandbox) · [Windows loopback policy](https://learn.microsoft.com/en-us/windows/apps/develop/networking/sockets)

The `net.tcp-http` fixture covers nonblocking and blocking connect, address truncation, refused connect, epoll readiness, vectored I/O and half-closing each direction. The Node HTTP cases run the original Alpine Node and libuv over localhost. [Test commands](../tests/elf-runtime/README.md)

### musl threads on macOS

The worker maps a supported shared-address-space Linux `clone` to a host pthread. It installs the child's guest stack and `TPIDR_EL0` value, publishes the requested parent and child TIDs, and releases a shared futex waiter after clearing the exit TID. Futex waits recheck the word under the process lock and release that lock while sleeping. The worker supports wait, wake, bitsets, and requeue within the same address space, including musl's join and condition-variable paths.

Darwin reserves `x18`, so the translator keeps the guest's `x18` in the guest thread's state (`virt_x`), so any program may use it. The [musl regression commands](../tests/elf-runtime/THREADING.md) run the same test ELF files and loader on macOS and Linux.

### Original Alpine Node.js on the macOS worker

The worker starts the Alpine AArch64 `nodejs-22.23.5-r0` PIE with the original musl, from an Alpine 3.21.3 AArch64 rootfs that has that Node package and its dependencies. musl maps the shared libraries, resolves symbols, applies relocations and runs initializers; the shadow engine translates all of it, and V8's generated code, as it runs.

```sh
rootfs=/path/to/alpine-node-rootfs
build_dir=$(mktemp -d /private/tmp/elf-runtime.XXXXXX)
sh runtime/build.sh "$build_dir"
"$build_dir/elfrun" run --rootfs "$rootfs" /usr/bin/node --version
"$build_dir/elfrun" run --rootfs "$rootfs" /usr/bin/node -p '40+2'
```

`--version` prints `v22.23.5`. Default JavaScript evaluation prints `42` and exits successfully. The [Node regression](../tests/elf-runtime/README.md#原版-nodev8) also checks TurboFan and executes a compiled Wasm function. The nodejs.org ARM64 Linux build examined here has a fixed-address executable layout and needs a different address-space path.

## Alpine CPython

Install Alpine's `python3` into a copy of the matching Alpine 3.21.3 rootfs.

```sh
sh runtime/build.sh "$build_dir"
"$build_dir/elfrun" run --rootfs "$rootfs" /usr/bin/python3 -c 'print(40+2)'
"$build_dir/elfrun" run --rootfs "$rootfs" /usr/bin/python3 /app/main.py
```

On Windows, build with `--alpine-rootfs` and `--python3`. The build packages the selected rootfs's regular files into `python-rootfs.bin`. Add scripts before packing and pass their guest paths to Python. Windows reports directories inferred from the packaged files.

```powershell
python tests/windows/fixtures.py work/windows-runtime --alpine-rootfs "$rootfs" --python3
.\work\windows-runtime\vmia.exe run --root .\work\windows-runtime\python-rootfs.bin /usr/bin/python3 -c 'print(40+2)'
```

Guest script and standard-library files are read-only. On Windows, native extensions come from the packed rootfs, so repack it after adding extensions or updating their binaries. [Python regression commands](../tests/elf-runtime/README.md#alpine-python3)

## Alpine CLI tools

Install the original `ripgrep`, `vim` and `tmux` packages in the matching Alpine 3.21.3 rootfs. On Windows, build with `--alpine-rootfs` and `--cli-tools`. The Windows build packages the rootfs as `cli-rootfs.bin`.

ripgrep uses zero-time FD readiness checks and replaces pages inside its own private anonymous mappings for allocator arenas. The workers check the complete range before accepting a fixed replacement. Windows also uses a waitable timer for relative guest sleeps. [Windows timer API](https://learn.microsoft.com/en-us/windows/win32/api/synchapi/nf-synchapi-setwaitabletimer)

The Vim regression edits a buffer in Ex mode with the rootfs mounted read-only. The tmux version probe runs on the workers. The original Alpine tmux passes the detached two-pane test on Linux and in the macOS runtime instance. The test creates a server, opens two panes, reads each pane's output with `capture-pane` and shuts down the server. [CLI regressions](../tests/elf-runtime/README.md#alpine-cli-工具) · [tmux server source](https://github.com/tmux/tmux/blob/3.5a/server.c) · [tmux pane spawning source](https://github.com/tmux/tmux/blob/3.5a/spawn.c)

## Freestanding static PIE

The macOS worker runs freestanding AArch64 static PIEs like any other program, on the shadow engine. The [ELF JIT tests](../tests/elf-runtime/README.md#真实-linux-elf-的-jit-失效和执行租约) include one that maps a shared backing object twice, writes code through the guest RW address and calls it through the guest RX address, also from a second thread.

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
