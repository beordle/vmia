# VMIA

VMIA runs Linux ELF programs through user-mode runtime workers. The Apple Silicon macOS worker supports fixed-address AArch64 ELF translation, guest JIT code, and Alpine rootfs workloads. The Windows worker has an x86-64 execution path. The regression suite can also run fixtures directly on Linux for comparison.

Build and test the shared runtime using the [runtime build guide](runtime/README.md) and the [ELF regression suite](tests/elf-runtime/README.md). The [platform baseline](tests/elf-runtime/BASELINE.md) records the latest shared results.

The desktop and Linux checkpoint workflows below use the compatibility runtime under `runtime/legacy/`.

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
- [Cross-platform Linux and Android runtime design](outputs/cross-platform-linux-android-runtime.md)
- [Archived macOS native probe](experiments/macos-native-poc/)
