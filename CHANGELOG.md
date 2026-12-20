# Changelog

What changed for users of VMIA, release by release. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/); versions are the release tags without
their `v` (`v0.1.0-alpha.5` is `[0.1.0-alpha.5]`). VMIA is Alpha: any release can change the
command line, the snapshot format and what runs.

Before a tag is pushed, its section replaces `[Unreleased]` here (and a new, empty `[Unreleased]`
goes above it); the release workflow publishes that section as the release's notes and refuses a
tag without one (`runtime/refactor/51-release.md`, section 5.1). The nightly prerelease's notes are
the `[Unreleased]` section of its commit.

## [Unreleased]

The first public development line. Everything below is new to users of this repository.

### Added

- `vmia run`: unmodified Linux ELF programs as ordinary user processes on Linux x86-64 and Windows
  x64, with no virtual machine and no administrator rights; `--root`, `--upper`, `-v`, `-e`, `-w`,
  `--user`, `-p`, `--egress`, `--cpu`, `--trace` and `--debug gdb=PORT` (a GDB/LLDB server).
- `--debug gdb-follow-fork`: with `--debug gdb=PORT`, a fork's child serves its own GDB/LLDB
  session on a fresh loopback port it prints, so a controller can debug every process of a
  multi-process guest; an attached but idle session now runs at full speed.
- Syscall User Dispatch (`prctl(PR_SET_SYSCALL_USER_DISPATCH)`): a guest thread can redirect its
  own system calls to a user handler, blocking out-of-range calls with SIGSYS unless a selector
  byte allows them. Modern Wine uses it so a Windows program's syscall stubs reach Wine's
  dispatcher; glibc and some sandboxes use it too.
- `vmia shell`: a login shell in an Alpine Linux 3.21.3 root that vmia downloads, checks and keeps
  itself, with packages installed by `apk` kept between runs; `vmia import` installs that root from
  a file when offline.
- Named instances: `--name`, `vmia ps`, `vmia stop`, `vmia exec`, and `vmia run -d` in the
  background with a log.
- Snapshots: `vmia snapshot` saves a running process (memory, threads, open files, pipes, the
  terminal) and `vmia restore` resumes it, on the same machine or another; a running process moves
  between Linux x86-64, Windows x64 and WebAssembly. `vmia restore URL` asks before restoring a
  snapshot from another machine.
- The browser page (<https://play.wisp.me>): an Alpine shell in `vmia.wasm`, with no COOP/COEP
  headers needed; **Download file** saves the session for `vmia restore`, **Share link** uploads it
  for 7 days, **Load…** or a dropped file restores a session or runs a dropped Linux program;
  outbound network through a Wisp relay.
- One-line installers: `curl -fsSL https://play.wisp.me/install.sh | sh` (Linux, macOS) and
  `irm https://play.wisp.me/install.ps1 | iex` (Windows), without root, checking each archive
  against `SHA256SUMS.txt`; `--restore URL` installs and resumes a shared session.
- Release archives for Linux x86-64 and AArch64, Windows x64 and ARM64, macOS (one universal
  `vmia`), and the WebAssembly modules; `@vmia/runtime` on npm (the `alpha` dist-tag).
- A nightly prerelease of `main` under the tag `nightly`, built only from a commit whose suites
  passed: `install.sh --version nightly`, `install.ps1 -Version nightly`. Default installs never
  get it.
- Cross-architecture IR JIT memory fast paths (`emit_aarch64.c`, `emit_x86_64.c`, `ir_jit_fast.h`):
  intra-block base+displacement TLB envelope coalescing (256-byte sliding envelopes collapsing
  consecutive same-base scalar/vector/stack accesses to 1 native instruction), contiguous non-CoW
  RW superpage extent bypass (`rw_ext`) allowing unaligned cross-4 KiB reads/writes without slow
  traps, and a dedicated thread-stack superpage fast lane (`stk_ext`) for main, pthread, and
  goroutine stacks.
- A homepage at <https://wisp.me/> (and <https://wisp.me/zh/> in Chinese): what vmia is, the
  install commands, performance numbers from the nightly matrix and what it is not; it replaces
  the unrelated demo that was there. Deployed on each change to `website/` and each release.
  It also draws how vmia is built, where a snapshot has been resumed (from
  `tests/migrate/MATRIX.json`, the tests' own record, so each cell names the test that shows it),
  a five-way performance comparison (bars say "measuring" until the nightly matrix has the
  numbers) and what other ways of running Linux programs ask of you, with a source for each claim.

- Cross-architecture Linux ELF execution via the native IR JIT (`ir-jit`): AArch64 Linux programs
  run directly on x86-64 Linux (`vmia run`), and x86-64 Linux programs run natively on Apple Silicon
  macOS without Rosetta 2 (`vmia run --engine ir-jit`, or automatically under default `--engine auto`
  when Rosetta 2 is absent or `vmia` is a thin `arm64` build), including dynamic linking
  (`PT_INTERP`, `dlopen`), `fork`/`vfork`/`execve`, `pthreads`, Linux signal frames
  (`rt_sigaction`/`sigaltstack`), and a lock-free cross-process shared machine-code cache
  (`IrJitShare`) with deterministic `.so` base-address hinting, ASLR-safe `$VMIA_HOME` disk
  persistence across invocations, a 16-entry inline Return Address Stack (RAS), 2-instruction
  zero-memory-traffic native self-loop latches, cross-block vector register pinning (`v8..v15` /
  `xmm8..xmm15`, keeping 256-bit `YMM0..3` / `V0..V7` resident across chained blocks and self-loops)
  paired with block-local SSA `IR_V128` vector register allocation (`v16..v31` / `xmm4..xmm15`) and
  intra-block vector state forwarding, and native host lowering for packed integer/media SIMD,
  256-bit AVX/AVX2, FMA3, and hardware `CRC32C` / AES-NI / `PCLMULQDQ` instructions.

- `--debug syscall-stats=SECONDS`: each guest thread counts its system calls and the time spent
  in them, and prints the most frequent every SECONDS and as it ends, as `strace -c` does for a
  process.
- `--debug shadow-trap-sites=SECONDS` (x86-64 guests): which instructions the worker executes for
  the guest, and how often, per guest address, with the instruction's bytes; also where signals
  stopped threads and where self-modifying code wrote. Printed when a process ends, and every
  SECONDS (`0`: only then).

### Changed

- The play.wisp.me page and the installers it serves are deployed from release tags, the same
  version as the archives, no longer from `main`.
- The macOS archive's `vmia` is universal: AArch64 guests natively on Apple Silicon, x86-64 guests
  (and the browser page's snapshots) under Rosetta, and natively on an Intel Mac.
- A sparse file in tmpfs (`truncate -s 1T /dev/shm/f`, or a write far past the end) costs the
  pages written, no longer its whole size in host memory: on Linux, macOS and Windows (where a
  write far past the end commits only the pages written, and a mapping of the file commits a page
  when the program first touches it, not the file's size at `mmap`; a touch past the end of the file
  is `SIGBUS`, and a system call's copy there `EFAULT` on every host), and in WebAssembly as far
  as its object reaches; reading it, saving it in a snapshot and
  `SEEK_DATA`/`SEEK_HOLE` find its holes; a damaged snapshot that names such a file, or a run of
  bytes it does not hold, is restored or refused at once.
- macOS, x86-64 guests: a program linked at a fixed address below 4 GiB (0x400000, 0x1000000) can
  run, where the x86_64 `vmia` used to refuse it ("Darwin cannot map this ELF at its linked
  address"); a snapshot of an instance with a child process restores on the Mac it was taken on;
  and a snapshot no longer times out waiting for a child forked just before it.

### Fixed

- `mmap`, `mprotect`, `madvise` and `munmap` in a process with tens of thousands of mappings now
  cost about what they cost with a few, as on Linux: each looked at every mapping the process had,
  twice in the kernel's checks and once more, through a search per mapping, in the translator's,
  and took milliseconds. A Windows program under Wine makes that many (Chromium's renderer in Bambu
  Connect spent most of its time there): with 32768 mappings a change took about 17 ms and now takes
  about 17 us, against about 14 us with 64 (`tests/linux/regions_many.c`, in a 4-vCPU container).
- `epoll_wait` in a process that watches hundreds of idle pipes and sockets now costs about what
  it costs with a few, as on Linux: every wait looked at every watched descriptor, under two
  instance-wide locks, and every wake from another process looked at every wait point the process
  had ever watched. A Windows program's server under Wine (wineserver) watches each client's pipes
  and sockets: with 1050 idle descriptors a round trip through a server's epoll took 6 to 28 times
  what it took with 12, and now takes the same. A wake no longer polls every host descriptor the
  process holds, one system call each.
- A program no longer gets a `SIGTRAP` it never asked for when a signal comes while it runs
  `PUSHF`: the worker single-steps a thread to a safe point to deliver a signal, and the flags a
  `PUSHF` saved then had the worker's trap flag, so a later `POPF` of them turned single-stepping
  on. Wine's system call dispatcher restores flags so, and a Windows program under Wine ended with
  `Unhandled exception 0x80000004` (`EXCEPTION_SINGLE_STEP`) now and then (`tests/linux/pushf_steer.c`).
- `/proc/PID/syscall` and `/proc/PID/task/TID/syscall` say which system call a sleeping thread
  is in, with its arguments, stack pointer and program counter, as on Linux ("running" for one
  that runs): how to find what a hung program waits for, from `vmia exec`. A process stopped by
  `SIGSTOP` while in a call shows that call, one stopped just after a signal handler's frame was
  set up shows the handler's registers, one stopped while it ran shows where it was, and a zombie
  (also a process whose first thread exited while others run) reads `-1 0x0 0x0`, as on Linux.
- `mov %cs, ...` and `mov %ss, ...` in 64-bit code run at native speed: each was executed by the
  worker, about 500 times slower than the instruction. Wine stores both on every Windows system
  call, so a Windows program under Wine spends less time in the worker (`tests/linux/segment_read.c`).
- A program started by another program of the same instance (a shell's commands, every process
  of Wine or of a Chromium-based application) no longer calls functions of libraries that an
  earlier process ran through the worker each time: such a call took about 90 times as long as
  natively, for good, and now runs linked as in the first process (`tests/linux/shared_link.c`).
- A thread that waits for a pipe or a socket whose other end another process of the instance
  writes (a blocking `read`, `epoll_wait`, `poll`) is woken by that process itself on Linux, not
  through a helper thread of its own process: a round trip between two processes took about 2.5
  times as long as natively and now about 1.2 to 1.4 times. Wine's calls to its server are such
  round trips (`tests/linux/pipe_wake.c`).
- Pipes of different processes of an instance are written and read at once, each under a lock of
  its own: they took turns under one lock for the whole instance, so four processes using pipes of
  their own at the same time each took about 5 times as long as one alone, and now 1.3 times (natively
  1.0; `tests/linux/pipe_parallel.c`). A Wine program's threads in several processes all talk to
  the Wine server through pipes.
- `--debug shadow-perfmap` no longer kills the guest with `SIGSYS` in the worker's system call
  filter: the map is opened before the filter is installed, and the instance's processes all write it.
- `/proc/PID/fd` of another process lists every descriptor it has open: it stopped at 4096.
- An instance can now have 65536 shared open files, 65536 files in flight in `SCM_RIGHTS` and
  262144 holds of them on Linux and macOS (4096, 4096 and 65536 before): Wine's server, which sends
  each section a process maps as a memfd, got `ENFILE` ("Too many open files in system") under
  Chromium once processes could open more than 4096 descriptors.
- A guest process's descriptor table now grows as Linux's does, up to `fs.nr_open` (`1 << 20`),
  and `RLIMIT_NOFILE` starts as the limits `vmia` itself was started with (soft 1024, hard 524288
  where the host has none), so a program can raise its soft limit to the hard one and open as many
  descriptors as on Linux: the table was a fixed 4096 with both limits at 4096, and Wine's server,
  which keeps a memfd for each section a Windows process maps, ran out under Chromium (Bambu
  Connect stayed on its spinner). `/proc/PID/limits` and `FDSize` say so; on macOS the Darwin
  guest keeps 4096.
- An `AF_INET6` UDP socket now takes an IPv4 address in `connect`, `sendto` and `sendmsg` as its
  IPv4-mapped address (`::ffff:a.b.c.d`), as Linux does (`IPV6_V6ONLY` still refuses it): vmia
  refused it with `EINVAL`, so glibc's `getaddrinfo`, which tries such a connection to sort its
  answers, put every IPv6 address before the IPv4 ones even on a host with no IPv6 route.
- The `/etc/hosts`, `/etc/resolv.conf` and `/etc/hostname` vmia makes for the guest (and the GPU
  manifests it provides) can now be passed to another process with `SCM_RIGHTS`, as any open file
  can on Linux, the two sharing its offset: `sendmsg` refused them with `EOPNOTSUPP`, and Wine's
  server then killed the Windows process that had opened its `hosts` file (a Chromium network
  service).
- `open` with `O_CREAT` (or `O_TMPFILE`) while a process has as many descriptors open as its
  `RLIMIT_NOFILE` allows now fails with `EMFILE` and makes no file, and `open` of a missing name
  there is `EMFILE`, not `ENOENT`, as on Linux: the file used to be made first, so each anonymous
  mapping Wine's server failed to make for want of a descriptor left an empty temporary file behind.
- In WebAssembly (`vmia.wasm`), a process no longer runs code that another process has at the same
  address: two programs loaded at one base, or a fork that wrote other code where its parent's
  was, could take turns running each other's, most often with `--debug aot=off`; wineserver and
  the Wine client died of SIGSEGV within seconds so, and `wine cmd /c ver` now runs there.
- In `vmia.wasm` (Node and the browser page), a directory made in the in-memory root (or any
  tmpfs) after files had been removed there no longer refuses everything inside it with
  `No such file or directory` while `stat` of it works: `wine wineboot -i` left
  `C:\windows\system32\drivers` so, and no driver could be installed.
- `vmia.wasm` (Node and the browser page): the memory of the code it makes while it runs is now
  bounded. Each batch of hot blocks was a WebAssembly module that was never let go of, and Node 22
  kept a copy of the whole function table for each: Wine's `wineboot` grew the JavaScript heap to
  about 3.7 GB and a program that keeps making new code ran out of heap. Code no process can reach
  any more is let go of, and beyond a budget (`--debug jit-budget=MIB`, default 64) the oldest is
  evicted and made again when it is hot again; `wineboot`'s heap stays under 25 MB.
- In the browser page, Node and `--debug interp`, `int n` for a vector a 64-bit process may not
  use reports the kernel's error code (`n << 3 | 2`, so Wine raises the Windows exception it
  raises natively), `int 4` is SIGSEGV after the instruction and `icebp` is SIGTRAP, as on Linux.
- On Linux x86-64, a guest whose code jumps into code it mapped at an address of its own above
  vmia's arena (`0x5000_0000_0000`), or writes and runs code there, no longer ends with vmia's own
  SIGSEGV (or hangs): Wine 12 maps a Windows program's image there, and Bambu Connect (an Electron
  app) ended so while it started. A jump there into memory that is not executable is now
  the guest's SIGSEGV, as on Linux.
- On Linux, a guest's extended-attribute calls (`setxattr`, `getxattr`, `listxattr`, `removexattr`
  and their `l` and `f` forms) on files in host directories no longer end the whole instance with
  `SIGSYS` (status 159): `apk add` of a package that sets a file capability
  (`security.capability`), such as `gstreamer-ptp-helper`, now installs.
- AArch64 guests with several threads (macOS on Apple Silicon, Windows ARM64, the Linux AArch64
  worker) no longer crash now and then in vmia itself when code they run is dropped and its memory
  reclaimed while another thread is between a call and its return: a thread could return into
  translated code that had already been freed.
- In WebAssembly (`vmia.wasm` in Node or the browser page), a large reservation of address space
  that allows nothing (`mmap` with `PROT_NONE`, as V8's 1 TiB sandbox, Go's and Java's heaps make)
  costs nothing until a part of it is made accessible: a 1 TiB reservation took 2.4 s and about
  450 MiB of the module's memory, each fork of the process about 30 s, and 16 of them at once ran
  the module out of memory (`memory access out of bounds`).
- In WebAssembly, `mremap` that moves a mapping to another 64 MiB of address space above 4 GiB no
  longer loses its bytes or stops vmia: a mapping of more than 4 GiB is copied a piece at a time
  (vmia aborted), and a large reservation of which a part was used moves only that part.
- A multithreaded native WebAssembly guest on `vmia-mt.wasm` no longer hangs after
  `pthread_cond_broadcast` wakes several waiters: `FUTEX_REQUEUE`, `FUTEX_CMP_REQUEUE` and
  `FUTEX_WAKE_OP` now reach threads that wait in their own worker.
- A multithreaded native WebAssembly guest on `vmia-mt.wasm` no longer hangs or runs a thread's
  start twice: a thread stays on the worker that first ran it, which holds its unwound frames.
- After `vmia restore`, every process of the instance reads the restored monotonic clock: a
  `vmia exec` process and a program the restored guest started with `posix_spawn` read the host's
  before, which could be seconds to days apart from (and behind) the rest of the instance.
- `vmia snapshot` of an instance whose child process is part-way through exiting waits for it to
  become a zombie and keeps it, instead of refusing with "the instance has another process" (seen
  with a shell loop that runs short-lived commands).
- macOS: `vmia snapshot` no longer times out now and then ("timed out waiting for peer processes
  to freeze ... st=5") when a child process of the instance ends just as the snapshot freezes it.
- On a Linux host without Landlock, or with `--root /`, a guest process no longer hangs for ever,
  now and then, in a file system call (`mkdir`, `stat`, ...) when several processes make such calls
  at once: the broker's answer could miss waking the process that waited for it.
- `vmia restore` of a snapshot with a terminal (the browser page's Save, `vmia run -t`) no longer
  ends now and then with SIGSEGV before the guest runs (about once in 1500 restores on a busy
  host): a kick, the host signal that stops a guest thread for a signal of its own (here the
  SIGWINCH the restored terminal sends), could reach the thread before it had its registers, and
  the x86-64 engine then read the state it had not yet set up. A new program's threads had the same
  window, rarely hit.
- x86-64 guests: an FS or GS memory operand with a 32-bit address size (the `0x67` prefix) now adds
  the segment base to the 32-bit offset in full, as the CPU does. Windows programs built with mingw
  read their TEB so (`mov rax, gs:[eax]`), and under Wine 12, which puts the TEB above 4 GiB, they
  crashed with SIGSEGV. `mov` with a direct address (moffs), the string instructions (`movs`,
  `lods`, `cmps`, ...) and `xlat` with an FS or GS prefix in 64-bit code now run instead of raising
  SIGILL, and a fault in `mov reg, fs:[address]` is now the guest's SIGSEGV instead of ending vmia.

### Known limitations

- macOS is compiled only: run by CI on GitHub's hosted macOS runners (virtual machines), not yet on
  a user's own Mac; no window (`--gui`) and no GPU (`--gpu`).
- Linux AArch64 and Windows ARM64 archives are checked for contents only, not run.
- On Windows, CI runs the worker without the default AppContainer sandbox.
- VMIA is not a security boundary: the guest runs with the user's own permissions.
- Process creation is slow (fork about 10 times, fork and exec about 20 times native on Linux).

[Unreleased]: https://github.com/beordle/vmia/commits/main
