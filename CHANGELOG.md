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

- `vmia restore --clock saved` (the browser page: `?clock=saved`): the guest's wall clock goes on from the
  snapshot's time, as its monotonic clock does, instead of jumping to now. For a snapshot that holds both ends of
  a connection, whose server would take the time the snapshot lay for silence and hang up
- In the browser page's desktop: the computer's own input method (Chinese and the like) types into the
  guest's programs; text and pictures are copied and pasted between the guest and everything outside it, with
  the usual keys; and a program that wants the pointer for itself gets it (Esc gives it back). The menu of a page
  that is one program's own has an input method switch, for programs that do not say where their caret is
  (`runtime/refactor/40-display.md`, section 4.2).
- In Chromium and the browsers built on it, except in a private window, opening the browser page again
  starts with the machine code the browser made on the visit before: the code a site ships is taken from
  its address each time, which the browser's cache keeps, and no longer from a copy of the page's own,
  which was compiled anew every time. A game restored into its map: 29 s before, 20 s now
  (`runtime/refactor/39-aot.md`, section 10.26).
- A slow or broken line no longer ends the start of the browser page: whatever it needs is asked for again
  for five minutes, and the page of one program says how much of its snapshot is there, and stays covered
  until the picture moves, instead of showing one that stands still.
- The browser page fetches the whole of a snapshot it restores lazily (up to 256 MiB) while the program
  already runs, so that the program does not stop later for a page of its memory; `?whole=off`: only what
  is used.
- The browser page can be one program's own: a site that describes the program (`build_web.sh --app`)
  shows a cover while it starts, then its window as large as the page or the screen, sharp at any size,
  with a menu for full screen, sound and keys.
- Snapshots carry the TCP sockets of the instance's own loopback: a listener keeps its port and the
  connections waiting for it, and a connection between two of its programs goes on with the bytes not
  read yet. A connection to the outside is still reset.
- In `vmia-mt.wasm`, reading the clock or drawing no longer interrupts every other thread.
- The browser page waits for the GPU as a Linux driver does: a frame drawn is done when the GPU has done it,
  and what a program draws no longer stops its other threads. Where the GPU is slow, sound broke off for half
  a second at a time before (`runtime/refactor/41-gpu.md`, section 3.2).
- A site can ship the compiled code of the program its page restores, made from what ran in the page
  (`?aot=train`, `vmiaAotTraining()`, `runtime/tools/aot_page_image.sh`), so that a first visit does not
  wait for it to be compiled (`runtime/refactor/39-aot.md`, section 10.23).
- A snapshot can be laid out in the order a restore of it reads it (`runtime/tools/snapshot_slim.c --order`,
  with the order the page gives after `?aot=train`), so that a page that restores it over the network
  reads one stretch from its beginning (`runtime/refactor/43-lazy-snapshot-cos.md`, section 5.2.1).
  Opened once more page by page (`--pages`), it is laid out by the pages that were touched, so that a
  restore fetches less (section 5.2.2).
- On WebAssembly, a lazy restore no longer loads shared mappings of a read-only root's files before the
  programs run: they come when they are read (section 5.2.3).
- 32-bit Windows programs under Wine on WebAssembly (Node; the browser page runs the same module): its
  engine runs 32-bit code in 64-bit processes now, as the native one does (`runtime/refactor/37-ir.md`,
  section 6.1), and makes WebAssembly of it, while it runs or ahead of time, as of 64-bit code: about six
  times as fast as interpreting it (`runtime/refactor/39-aot.md`, section 10.17). Tried with
  command-line programs and one that plays sound.
- In the browser page, hot code is compiled while it runs, also while the page records what to compile
  for the next visit: the recording used to turn the live compiler off
  (`runtime/refactor/39-aot.md`, section 10.13). `--debug jit=off` turns it off; `--debug aot-jit` is gone.
- In the browser page, programs that draw with desktop OpenGL through the distribution's own Mesa (its
  virgl driver), and Direct3D programs under Wine's Wayland driver, are drawn by the browser's WebGL2
  (`?gpu=webgl2`; `runtime/refactor/41-gpu.md`, section 6).
- Floating point on WebAssembly is compiled with the code around it: x87 arithmetic, which 32-bit programs
  do most of theirs with, takes a sixth to a tenth of the time it took, and code compiled while it runs has
  SSE arithmetic in place too (`runtime/refactor/37-ir.md`, sections 11.3 and 11.7). Code that sets the
  x87's precision to 53 or 24 bits, as Windows and Direct3D do, takes about a third less to two thirds
  less again.
- On WebAssembly, 32-bit code that goes over memory in loops is as fast as 64-bit code: a loop over
  64 KiB copies about 25 times as fast as before. `REP MOVS` and `REP STOS`, in 32-bit and 64-bit code,
  move whole pages at once, wherever source and destination are
  (`runtime/refactor/61-regions.md`, section 10.7).
- In the browser page, a snapshot holds the GPU state of programs that draw through Mesa's virgl driver:
  textures, buffers, shaders and what is bound. They go on drawing in another page, with a renderer of its
  own. What it cannot hold yet (queries that run, transform feedback, buffers shared as dma-buf, Vulkan) is
  refused with the reason; it used to restore to an empty context, without a word
  (`runtime/refactor/63-gpu-snapshot.md`).
- In the browser page, a session with a desktop (`?gui=`) can be saved too, and the saving of a session of several
  processes takes little of the page's memory.
- In the browser page, a program that draws with Mesa's virgl driver no longer loses what it draws when another
  one starts and asks what the GPU can do.
- `vmia run --gpu-caps virgl-es30-bc|virgl-es30|host`: the GPU that virgl drivers are shown, a named
  baseline by default, so that a snapshot restores on another GPU (`runtime/refactor/63-gpu-snapshot.md`,
  section 8). Only WebAssembly has the virgl renderer.
- In the browser page, a snapshot or a root file system that is loaded lazily (`?restore=`, `?lazyRoot=1`) is
  read ahead, several blocks at once, where the page has shared memory: a 316 MB session's restore over the
  Internet took 6 seconds instead of 125 (`runtime/refactor/43-lazy-snapshot-cos.md`, section 4.2). A restored
  program is translated for the next visit as one that was started is.
- A session restored lazily runs at full speed while parts of its memory are still to come: on WebAssembly
  each slower access to memory took a lock and a search until all of it had been loaded. A game restored
  in its map went from 21 to 40 frames a second with its drawing calls off
  (`runtime/refactor/43-lazy-snapshot-cos.md`, section 4).
- In the browser page on several workers (`?mt=1`), a program that draws, plays sound or uses the network
  runs beside its own other threads: only the calls that need the page's objects go to the first worker,
  and what a program submits to the GPU is queued there while the program goes on
  (`runtime/refactor/34-wasm.md`, section 6.4; `41-gpu.md`, section 3.1). A 32-bit
  Direct3D game under Wine makes about twice the frames a second it did, 38 to 43 for 13 to 20, with the
  drawing itself turned off (4-core Xeon without a GPU; with the drawing done on the same CPUs, 15 as before).
- `membarrier`, on every host that can give the barrier (`runtime/refactor/36-scheduler.md`).
- On hosts with a scheduler of their own (WebAssembly on several workers, Hypervisor.framework), a thread
  that gives its turn up over and over with no other to take it leaves its CPU to the machine's other
  work for 50 us at a time (`runtime/refactor/36-scheduler.md`).
- On several workers in WebAssembly, the code made for a program reaches the other workers block by
  block. The first worker copied every process's whole table for each piece it made, with the others
  stopped, which took a tenth of its time while a large program started.
- On several workers in WebAssembly, a program no longer ends now and then with `null function` as it
  starts: the table other workers look compiled code up in kept blocks of images that had gone.
- Guests may use RDFSBASE, WRFSBASE, RDGSBASE and WRGSBASE on every named x86-64 CPU baseline, whatever
  the host has, and are told so in AT_HWCAP2 as on Linux 5.9 and later. Wine does without two system
  calls for each call into Unix code.
- For whoever debugs an instance in WebAssembly: `vmia_threads()` lists what each guest thread does, and
  `vmia_watch_thread(TID)` sets one apart for the host's profiler; `node.mjs --image-file` works with
  several workers.
- On WebAssembly, programs leave compiled code far less often: for system calls made one after another,
  for changes between 64-bit and 32-bit code, and for blocks that took turns and were never compiled
  (`runtime/refactor/39-aot.md`, section 10.20).
- On WebAssembly, an access of x86-64 code that runs into a page it may not use reports that page's address
  (`si_addr`), as Linux does, and not where the access began.
- Shared memory on WebAssembly (`MAP_SHARED` files and memfds, the GPU's buffers) is read and written as
  fast as private memory again (`runtime/refactor/34-wasm.md`, section 4).
- OpenGL buffers that stay mapped while they are drawn from (`GL_ARB_buffer_storage`) work through the
  browser's WebGL2 (`runtime/refactor/41-gpu.md`, section 6).
- Programs that upload many textures through the browser's WebGL2 no longer stop drawing for good: the
  virtio-gpu device refused the buffer Mesa makes for a fence.
- Programs that draw through the browser's WebGL2 no longer wait for the GPU process at every change of
  context (`runtime/refactor/41-gpu.md`, section 6).
- The browser page starts in a browser without WebGL2 again, and a cross-origin isolated page no longer
  fetches code made ahead of time that its build cannot use.
- The browser page gives back the memory of code it has replaced with a newer translation. It kept every
  version before: a Windows game's page took 6.2 GB, and takes 2.8 GB (`runtime/refactor/39-aot.md`,
  section 10.18).
- In the browser page's desktop, a window that says it has one size keeps it, where the page used to
  stretch it over the screen and its program then took the pointer to be elsewhere
  (`runtime/refactor/40-display.md`, section 4).
- The number of files, sockets, pipes and locks an instance can have open is the same on every host: a
  Windows program with a thousand files open ended without a word in the browser page and on
  Windows hosts (`runtime/refactor/03-files.md`; Windows is compiled only).
- Sound for ALSA programs, and so for Windows programs under Wine: with `--audio` an instance has a sound
  card (`/dev/snd`, beside the `/dev/dsp` there was). The browser page has one by default (`?audio=off` for
  none) and plays 50 ms behind the guest, more only where that proves too little. A snapshot keeps
  the sound at its place against the picture; a moment of it may be lost
  (`runtime/refactor/62-audio.md`). Playback only; it has been heard on Linux through a recording and
  in Chromium, while macOS and Windows hosts are compiled only.
- arm64 and arm64e macOS programs, command-line and graphical, on Linux x86-64 hosts, as on Linux
  AArch64 ones: their code is translated, and their Metal drawing goes through the host's Vulkan (a
  hardware driver or Mesa's Lavapipe; its shader compiler needs the host's libLLVM). The files of
  macOS come from an installation of yours; none are distributed. Compiled shaders are kept in
  `$VMIA_HOME/cache/vk` (`runtime/refactor/06-hosts.md`, section 6.3.1).
- The AArch64 Linux `vmia` shares translated code between an instance's processes and keeps it between
  runs, as the x86-64 one does (`runtime/refactor/27-shared-translations.md`, section 17).
- The AArch64 Linux `vmia` starts Mach-O programs' threads and child processes and maps their commpage
  (`runtime/refactor/48-personality.md`, section 8). Only small static programs have been run there.
- An instance runs the programs of one system, which its first program decides: a macOS program started
  in an instance of Linux programs is `ENOEXEC`, as on Linux, and so is a Linux one among macOS programs;
  `vmia exec` says which of the two it was (`runtime/refactor/48-personality.md`, section 3.4).
- `vmia run --isa aarch64` (x86-64 Linux hosts): an x86-64 guest process may run AArch64 code on its
  own threads through the device `/dev/vmia-isa` (three requests: what runs, which AArch64 system
  calls the caller answers, and run from a register state until `hvc`, a forwarded call, a signal or
  a fault). AArch64 system calls made by that code take AArch64's numbers and structures; its
  translations share the pool and the file an AArch64 instance's use. The first step of running only
  an application's arm64 libraries translated in an x86-64 Android image
  (`runtime/refactor/60-native-bridge.md`). A snapshot is refused while the device is open.
- A native bridge for x86-64 Android 10 images: `runtime/tools/build_android_bridge.sh` makes a directory
  to lay over the image (`vmia run --isa aarch64 --root IMAGE:ro --upper DIR`), with which an app whose
  libraries are arm64 only installs and runs, its libraries alone translated. The AArch64 linker and C
  library come from an arm64 image of yours; none are distributed. The first step: native methods run on
  the app's main thread only (on others they throw), and arm64 code can make no threads, install no
  signal handlers and use no graphics yet (`runtime/refactor/60-native-bridge.md`).
- 32-bit ARM (AArch32) programs, armhf, armel and Android's armeabi-v7a, next to AArch64 ones, and each
  can exec the other: ARM and Thumb code, VFP and NEON, ARMv8's AArch32 AES, SHA and CRC32
  instructions, ARM EABI system calls, signals and threads, the kuser helpers page, static and
  dynamically linked programs (Alpine armhf and armv7). They run on Linux x86-64, on Linux AArch64
  with 4 KiB pages, on Windows x64 (run under wine only) and in WebAssembly (`vmia.wasm`, the browser
  page's); Windows ARM64, macOS (Apple Silicon and Intel) and iOS have the code for it, compiled but
  not yet run there. The arm64 ReDroid image boots with its 32-bit zygote on Linux x86-64, and on
  Linux translations are shared between processes and kept between runs, wherever a library is mapped
  the next time. No snapshots of them (`runtime/refactor/58-aarch32.md`).
- AArch64 programs run on Windows x64 too (run under wine only): static ones and Alpine's aarch64 root
  file system. macOS's x86-64 `vmia` takes them as well (compiled, not yet run).
- An instance's screen: `vmia run --gui=screen=WxH,wayland=off` (with `headless,` or on the host's
  window system) gives the guest a framebuffer, `/dev/fb0`, shown in a window of the host's display,
  and a multi-touch screen, `/dev/input/event0` (evdev, protocol B), that the window's pointer drives,
  and on a touchscreen each finger. ReDroid 10 draws its UI there through its own gralloc and is
  operated by tapping and swiping, no adb (`tests/android/run_redroid_shadow.sh` with
  `VMIA_ANDROID_SCREEN=720x1280`). On Linux (X11, headless), the browser page
  (`?gui=COMMAND&gui-settings=screen=WxH,wayland=off`: the page's touches are fingers, a finger keeps
  its slot), Windows (run under wine only) and macOS (compiled only).
- ReDroid 10 x86-64 boots on the Windows x64 worker to `sys.boot_completed=1`, with a shell through
  `vmia exec` (run under wine only: `tests/android/run_redroid_windows.sh`, the root one rootfs pack,
  a 64-bit zygote alone, since the Windows worker runs no 32-bit program). On the way, fixed for every
  host: `/proc/PID/ns/mnt` of a process an exec's new worker runs is its parent's namespace; and a
  descriptor of a start-up mount (such as `/dev/null`) or of a mount made at run time reaches a fork
  child or an exec's new worker after the process mounted something (it was refused, and the child
  ended); bind mounts of directories of an overlay root's lower layer (`apexd`'s
  `/system/apex/NAME`); and on Windows, Binder's buffer maps (`mmap` of `/dev/binder` was `EBADF`),
  a private file mapping at an address not on a 64 KiB boundary maps (ART's `boot.art` was `EACCES`),
  an instance no longer wedges when a process is killed while it holds the instance's shared lock,
  a thread that waits on the process table is no longer left asleep when another thread of its
  process waits too (logd stopped answering), and a thread that unmaps its own stack before it ends
  (every bionic thread's end) no longer ends its whole process, a fork child is in the mount
  namespace of the thread that forked (it went back to the instance's first after `unshare`), and a
  fork child no longer holds every page of its parent's private memory, only those not all zero.
- Supplementary groups up to Linux's 65536 (`NGROUPS_MAX`), where there were 32: `setgroups`,
  `getgroups`, `/proc/PID/status`, fork, threads, `execve` and snapshots keep them; more than 65536
  is `EINVAL`. `/proc/PID/status` shows `Groups:` as Linux does when there are none (a space).
- `mount -t proc` and `mount -o remount` of a proc mount (and of `/proc`), with Linux's options
  `hidepid=` (0, 1, 2, 4, or `off`, `noaccess`, `invisible`, `ptraceable`) and `gid=`: other users'
  processes are unreadable or invisible unless the reader is in that group or may ptrace them; the
  options show in `/proc/mounts` and `mountinfo`.
- `/proc/zoneinfo` and `/proc/vmstat`, and `/proc/meminfo` with all of Linux's lines, from the
  instance's memory (8 GiB in one zone, with Linux's watermarks for that size): Android's lmkd can
  read free memory when a pressure event comes. `/proc/pressure/memory` (PSI triggers) is there on
  every engine without a pager of the instance's, the shadow engine's included; nothing in the
  instance reclaims, so its totals stay 0 and no trigger fires.
- debugfs's `tracing` directory is tracefs, as Linux's automount makes it: Android 10's atrace
  (libcutils), which opens only `/sys/kernel/debug/tracing/trace_marker`, finds it.
- `/proc/PID/root`, the magic link to the process's root directory, as Linux has it: a path
  through it is resolved from the root, through the mount table.
- File capabilities (`security.capability`), as Linux has them, on host directories and in-memory
  file systems: with `--allow-setuid` (without it every mount is `nosuid`) `execve` gives a program
  the capabilities its file names (`CapPrm`, `CapEff`, `AT_SECURE`; revisions 1 to 3, the revision
  3 root checked against the user namespace, and `EPERM` when the bounding set withholds one the
  effective bit relies on); setting them needs `CAP_SETFCAP` and a valid value (v2 or v3); a
  write, a truncation, an `O_TRUNC` open or a `chown` removes them, and a write by a user without
  `CAP_FSETID` removes a set-user-ID bit. tmpfs keeps them, overlay copy-up carries them, and a host
  directory keeps the guest's in vmia's owner record (`user.vmia.owner`), never in the host file's
  own attribute. ReDroid's surfaceflinger runs with `CAP_SYS_NICE`; `tests/android/unpack_layer.py`
  carries the image's capabilities, and the boot script passes `--allow-setuid`.
- `/proc/PID/status` shows Linux's fields in Linux's order, the signal lines (`SigQ`, `SigPnd`,
  `ShdPnd`, `SigBlk`, `SigIgn`, `SigCgt`), `Umask`, `TracerPid` and `Seccomp` among them, of any
  process or thread; another process's `maps` and `statm` are readable to whoever ptrace's
  read check lets look (they were `EACCES`, even to root). A program started with `--user` (or by
  `vmia exec`) is dumpable, as after an exec, so its own user's processes may read each other.
- Generic netlink: `NETLINK_GENERIC` sockets and its controller, `nlctrl`, which looks families up
  by name or id and dumps them, as Linux's; a family the instance does not have (`nl80211`) is
  `ENOENT`, as on a kernel without it (Android's `wificond` no longer fails to make its socket).
- Socket diagnostics: `NETLINK_SOCK_DIAG`'s inet_diag lists the instance's TCP and UDP sockets as
  Linux does (dumps filtered by state, port and filter bytecode, lookups of one socket), for `ss`
  and Android's `netd`; `SOCK_DESTROY` is refused as on a kernel without `CONFIG_INET_DIAG_DESTROY`.
  A connected UDP socket bound to the wildcard now reports the address it sends from.
- iptables: the `nat` table; the `tcp`, `udp`, `icmp`, `icmp6`, `connmark`, `state` and `u32`
  matches; the `CONNMARK`, `NFLOG`, `TCPMSS` and `REJECT` targets and the DROP verdict, checked as
  Linux's x_tables checks them, so that `iptables-restore` takes the rules Android's `netd` installs.
  The rules are counted; DROP and REJECT do not drop traffic, and `nat` translates nothing.
- `/proc/PID/cmdline` and `environ` read the process's memory as it is now, as Linux does: a
  program that renames itself by writing over its arguments (Android's zygote, setproctitle) shows
  the new name to `ps` and `pidof`. `/proc/PID/cgroup` and `/proc/cgroups`.
- ptrace between IA-32 and x86-64 programs as Linux has it: a 32-bit tracer (Android's
  crash_dump32) sees registers, words, siginfo and `struct user` in its own layout, GETREGSET is in
  the tracee's; `struct user` of x86-64 is 928 bytes.
- Control groups: the `cgroup` (v1), `cgroup2` and `cpuset` file systems as Linux's, one set of
  hierarchies per instance. `cgroup.procs` and `tasks` list and move processes and threads, an exited
  process leaves its cgroup at once (Android's init no longer waits 200 ms each time a service ends),
  cpuset's `cpus` and `mems` follow Linux's rules and bound what `sched_getaffinity` reports (the
  host does not pin threads); the controllers' other values are kept, not enforced.
- tracefs with `trace_marker`, `trace` and `tracing_on` (at `/sys/kernel/tracing` and `mount -t
  tracefs`): Android's atrace markers are recorded instead of failing to open; no events or tracers.
- The memory controller's event interface of cgroup v1 (`memory.pressure_level`, `memory.oom_control`,
  `cgroup.event_control`), checked as Linux checks a registration: Android's lmkd now starts and stays up.
- `reboot(2)`: a power off or halt ends the instance as its init killed by SIGINT (`vmia run`
  returns 130), a restart as by SIGHUP (129), as a container's runtime reports a reboot inside it;
  in a PID namespace of the guest's own, only that namespace ends.
- `syslog(2)` (`dmesg`) and `/proc/kmsg` (Android's logd) read the instance's kernel log as Linux's
  do: one reader whose reads take the records, `READ_ALL` and the clear, `kernel.dmesg_restrict`.
- `ioprio_set` and `ioprio_get`: a thread's I/O priority as Linux keeps it (per thread, inherited
  by new threads and fork children, read back by thread, process group or user).
- 32-bit x86 (IA-32) Linux programs in an x86-64 instance on the Linux host, as Linux's
  `IA32_EMULATION` runs them: `int $0x80` system calls with IA-32 numbers and structures converted
  once in core, IA-32 signal frames and vDSO, TLS through `set_thread_area`; an Android image's
  32-bit half (`zygote_secondary`, the media services) runs: `modify_ldt` and LDT selectors (32-bit
  ART's thread register), and ashmem's 32-bit ioctl numbers. Not yet on macOS, Windows or
  WebAssembly, and a snapshot is refused while one runs (`runtime/refactor/57-ia32.md`).
- The instance's own system clock: a guest with `CAP_SYS_TIME` sets the wall clock
  (`clock_settime`, `settimeofday`) and the time zone for every process of its instance, never the
  host's; an RTC (`/dev/rtc0`, `/sys/class/rtc/rtc0`) with `RTC_RD_TIME` and `RTC_SET_TIME`; the
  alarm clocks (`CLOCK_REALTIME_ALARM`, `CLOCK_BOOTTIME_ALARM`) read, sleep and take POSIX timers.
  Snapshots keep what the guest set.
- `/dev/kmsg` in every instance: the instance's own kernel log ring, written and read with
  Linux's record format, sequence numbers, `EPIPE` for a reader overtaken and `poll` (Android's
  `init` and `logd` log there).
- `vmia run`: unmodified Linux ELF programs as ordinary user processes on Linux x86-64 and Windows
  x64, with no virtual machine and no administrator rights; `--root`, `--upper`, `-v`, `-e`, `-w`,
  `--user`, `-p`, `--egress`, `--cpu`, `--trace` and `--debug gdb=PORT` (a GDB/LLDB server).
- `--debug tsc-hz=HZ`: report the guest's TSC (the emulated RDTSC/RDTSCP and the vDSO's clocks) at a
  chosen constant rate, so the cycle-timing checks in anti-tamper programs stay believable under
  translation while the wall clock is unaffected (`runtime/refactor/56-virtual-time.md`).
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
- `/dev/vmia-swap`, in WebAssembly: a program moves data it does not need now out of its memory with
  `pwrite` and reads it back with `pread`, by offset. Where the bytes go is the embedder's to say
  (`swap: {module, config}` of `Vmia.load`; without it there is no such device), and they are kept in
  neither the program's memory nor VMIA's. Each open is an area of its own, which goes with its last
  descriptor (`runtime/refactor/62-swap-device.md`).
- `embed/js/swap_http.mjs`, a backend of `/dev/vmia-swap` for pages: their server keeps the data.
- `embed/js/swap_file.mjs`, one for Node: a file for each area in a directory.
- A native wasm32 program whose threads want more memory than the host will set aside gets the most it
  will, rather than not starting (`runtime/refactor/54-native-wasm-guest.md`, section 2.10).
- What a worker sends to `/dev/vmia-swap` or a host file is let go of at once. WebKit counts a shared memory as
  each thread's own, so its garbage collection left GBs of such copies when the memory was large.
- Threads of a native wasm32 program wait for each other and wake each other within WebAssembly. Each such call
  went out to JavaScript, which was slow and left garbage that WebKit collects late. Programs have to be linked
  again with the SDK (`runtime/refactor/54-native-wasm-guest.md`, section 2.8).
- In WebAssembly, a thread of a native wasm32 program can start others (`pthread_create` answered `ENOSYS`
  there), a thread that waits for the one it started no longer hangs in WebKit, and a thread's kernel
  stack is used again when it ends (`runtime/refactor/54-native-wasm-guest.md`, section 2.8).
- In WebAssembly, the threads of native wasm32 programs reach the files of an embedder's `hostfs` server.
  Every thread can create, remove, rename, look up and list files, and read into memory the program just
  allocated; only the first one could (`runtime/refactor/54-native-wasm-guest.md`, section 2.3).
- In WebAssembly, threads of a native wasm32 program that allocate memory at once no longer wait for each other: `malloc`
  and `free` of the wasm32 SDK keep a small cache for each thread, and a futex call no longer takes a lock of the
  JavaScript engine (`runtime/refactor/54-native-wasm-guest.md`, section 2.10).
- In WebAssembly, a native wasm32 program ends when it exits or runs out of memory, whatever C++ exceptions it catches.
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
- Linux system calls a guest could not make before: `openat2` (with `RESOLVE_*` scoping),
  `splice` and `tee` (between pipes, files and sockets, without copying through the guest),
  `sched_setattr`/`sched_getattr`, `ioprio_set`/`ioprio_get`, `personality` and `readahead`; a
  thread's scheduling policy, priority, nice value and CPU affinity are kept per thread (one
  thread can set another's), inherited by its children and saved in snapshots.
- Signal-driven I/O (`F_SETOWN`, `F_SETSIG`, `O_ASYNC`, and `FIOSETOWN`/`SIOCSPGRP`/`FIOGETOWN`/
  `SIOCGPGRP` through `ioctl`) on AF_UNIX sockets: `SIGIO` when data or a connection arrives and when
  the peer shuts down or closes, kept in snapshots. `statx` reports `STATX_MNT_ID` and
  `STATX_ATTR_MOUNT_ROOT` for a path and for an open file (the mount it was opened through, a bind
  mount's own, kept after a lazy unmount, also in `/proc/PID/fdinfo`'s `mnt_id:`); terminals answer
  `TCGETS2` and `TCSETS2`/`TCSETSW2`/`TCSETSF2`, and keep the speeds `BOTHER` sets. `/proc/PID/status`
  shows `VmLck`.
- `/proc/PID/maps`, `environ`, `auxv`, `cwd` and `root` of another process (as ptrace's read check
  allows), `/proc/cmdline`, `/proc/devices`, `/proc/sys/kernel/random/uuid`, `cap_last_cap`,
  `overflowuid`/`overflowgid` and other read-only sysctls, and `/proc/sys/user/max_user_namespaces`,
  which `unshare(CLONE_NEWUSER)` and `clone` obey per namespace as Linux does (`ENOSPC`).
- A guest running as a user other than root now behaves as Linux does for that user: it stays
  dumpable from its first instruction (other processes of the same user read its `/proc/PID`
  files), it reads another process's `/proc/PID/fdinfo` when ptrace would let it, it may write
  `/proc/sys/user/max_user_namespaces` inside a user namespace it made, and `link` follows
  `protected_hardlinks`. `PR_SET_PDEATHSIG`, `/proc/PID/oom_score`, the scheduling columns of
  `/proc/PID/stat` and `fchown` of a pipe are new.
- `vmia import` and the image `vmia shell` downloads keep the archive's owners, groups and
  set-user-ID and set-group-ID bits (Alpine's `/etc/shadow` is `root:shadow` again), and every guest
  user, not only root, can list `vmia shell`'s `/`. Images imported before keep their old view until
  imported again.
- POSIX ACLs on in-memory file systems (`tmpfs`, `/dev/shm`): `system.posix_acl_access` and
  `system.posix_acl_default` are kept, decide who may open, search, make and remove files, change
  with `chmod`, and a directory's default ACL gives new files their permissions instead of the umask.
- POSIX message queues (`mq_open`, `mq_send`, `mq_receive`, `mq_notify` by signal or by thread,
  `mq_unlink`) shared by all of an instance's processes, the `mqueue` file system and
  `/proc/sys/fs/mqueue`; a blocking `recv` on a netlink socket now waits for a message. A snapshot
  is refused while a queue exists.
- Device nodes on in-memory file systems: `mknod` of a character or block device with `CAP_MKNOD`;
  `/dev`'s memory devices (null, zero, full, random, urandom) open by their numbers, any other is
  `ENXIO`, and none opens on a `nodev` mount. `mount(MS_REMOUNT)` changes a mount's flags.
- `msync`, `mincore`, `mlock` and `madvise` treat a `PROT_NONE` mapping as mapped; `execve` takes an
  ELF executable whose header has no size or version, or whose program headers lie outside its
  loaded segments, as Linux does.

- `--debug syscall-stats=SECONDS`: each guest thread counts its system calls and the time spent
  in them, and prints the most frequent every SECONDS and as it ends, as `strace -c` does for a
  process.
- `--debug shadow-trap-sites=SECONDS` (x86-64 guests): which instructions the worker executes for
  the guest, and how often, per guest address, with the instruction's bytes; also where signals
  stopped threads and where self-modifying code wrote. Printed when a process ends, and every
  SECONDS (`0`: only then).

### Changed

- A snapshot laid out for others to fetch (`tools/snapshot_slim.c`) is about a fifth smaller: its memory is
  compressed in groups of 256 KiB, and what else it holds is compressed too. Files that older versions took no
  longer restore ("unsupported snapshot format"): take them again (`runtime/refactor/43-lazy-snapshot-cos.md`,
  section 5.3).
- In WebAssembly and on macOS's hypervisor engine, a thread that waits for input is answered sooner
  beside threads that compute: threads take turns by the CPU time they have used, 3 ms at a time, and one
  that only waits for another in a loop lets it run first (`runtime/refactor/36-scheduler.md`, section 3).
- The browser page shows its first prompt sooner: the root file system comes compressed (3.5 MB in place
  of 8.0 for Alpine's), and the code made ahead of time comes while the shell already runs. On an
  emulated 50 Mbit/s connection in headless Chromium the first visit's prompt took 1.7 s in place of 3.0.
- In WebAssembly, translated code finds memory whose pages differ in what they allow as whole runs of
  pages: programs whose data, heap and stack are small, such as `awk` and `sh`, run faster
  (`runtime/refactor/39-aot.md`, section 10.24).
- In WebAssembly, starting a program and leaving one no longer goes through the whole address space:
  a shell script that runs small commands is about 2.5 times faster. Programs that map and unmap memory
  all the time are faster too (`awk` with an array by about 14%).
- In WebAssembly, a loop that goes over memory in steady steps looks once at how much of it may be used,
  and no longer at each address: a colour-keyed blit takes a fifth of the time in Node 22 and about a
  third in Chromium, a sum of an array less than a third, a histogram of bytes a fourteenth; programs
  without such loops change little, their code is 5 to 9 % larger. Images of code made ahead of time
  have to be made again (`runtime/refactor/61-regions.md`, section 10.7).
- In WebAssembly, a loop is translated as a loop, with its branches and joins inside, and no longer as
  one function for each piece of straight code: a colour-keyed blit takes half the time or less in
  Chromium and Node 22; programs that spend their time in calls change little. Images of code made
  ahead of time have to be made again (`runtime/refactor/61-regions.md`, section 10).
- In WebAssembly, translated code tells the engine which branches are almost never taken, where the
  engine takes such hints (Chromium does; Node 22 with `--experimental-wasm-branch-hinting`): in
  Chromium a byte-by-byte copy takes 26 % less time, recursive calls 15 % less, a sort 8 % less
  (`runtime/refactor/39-aot.md`, section 10.16).
- In WebAssembly, translated code no longer works out the CPU's condition flags between blocks that do
  not read them: a colour-keyed blit takes 17 % less time and a byte-by-byte copy 16 % less (Node 22);
  other loads change little. Images of code made ahead of time have to be made again
  (`runtime/refactor/39-aot.md`, section 10.15).
- `epoll_ctl` on an epoll that watches many descriptors no longer looks at each of them (8 times as
  fast with 400), nor does looking for a process that does not exist look at every one that ever
  ran. `sendmsg`, `recvmsg` and `socketpair` on AF_UNIX sockets take 10 to 15 % less time.
- arm64 macOS programs on an x86-64 Linux host: loads and stores go straight to memory instead of
  through a table of pages looked up in software. Code whose data is spread over many mappings, or
  at fixed addresses, runs 1.1 to 1.4 times as fast; loops over a few arrays run as before.
  `--debug no-direct-mmu` turns it off. Translations kept from earlier versions are made again
  (`runtime/refactor/56-host-emit.md`).
- AArch64 and AArch32 guests on an x86-64 host spend less time managing translations. The guest's
  kernel tells the translator which range of memory each mmap, mprotect, munmap or madvise changes:
  translated code outside it is kept without being read and compared again, and the threads of a
  process take the blocks another of them already found. A pair of registers stored to the stack
  (every function's prologue) no longer waits on the host's store buffer. An arm64 Android image
  boots in 43-50 s where it took 59-66 s (4 cores, no kept translations); translations kept from
  earlier versions are made again (`runtime/refactor/56-host-emit.md`).
- AArch64 and AArch32 guests on an x86-64 host: integer code is translated to shorter host code.
  Operations work on the registers their values are in, with constants as immediates; a comparison
  feeds its branch or conditional move directly; values stay in registers across guest memory
  accesses. An integer loop runs about 2.4 times faster than before; translations kept from earlier
  versions are made again (`runtime/refactor/56-host-emit.md`).
- AArch64 and AArch32 guests on an x86-64 host: a translated block goes on into the next one through
  a slot of the thread's own data that holds where that block's code is, instead of a hashed table
  that two hot blocks could keep taking from each other; a call pushes its return block from such a
  slot, and an indirect jump remembers its last target. The cache of blocks has four slots a set
  instead of two. A busybox shell loop runs about 1.7 times faster than before, call-heavy integer
  and libc code about 10%; translations kept from earlier versions are made again.
  `--debug ir-jit-exits` prints how a process's blocks left, by kind
  (`runtime/refactor/56-host-emit.md`, "块出口：链接槽").
- AArch64 guests on an x86-64 host: code in memory that can be written (ART's JIT code cache,
  other JITs) is no longer compared with its translation on every dispatch, only after the guest
  names changed code with `IC IVAU`, as the architecture requires; hot JIT code dispatches several
  times faster.
- AArch64 guests on an x86-64 host: the AdvSIMD permutations (`ZIP1`/`ZIP2`, `UZP1`/`UZP2`,
  `TRN1`/`TRN2`, `TBL`/`TBX` with up to four table registers, `XTN`, `SHRN`, `RSHRN`, `USHLL`, `SSHLL`,
  `REV16`/`REV32`/`REV64`) are translated to host vector code instead of a call into the instruction
  interpreter each time: a loop of them runs about six times faster, and Android's software rendering
  calls the interpreter about a quarter less.
- AArch64 guests on an x86-64 host: vector floating point (`FADD`, `FSUB`, `FMUL`, `FDIV`, the `FCM*`
  comparisons, `SCVTF`, `FCVTZS` on 32-bit lanes) runs as host SSE when the result is exactly the
  guest's (default FPCR, inexact already flagged, ordinary operands and results) and through the
  exact interpreter otherwise: a loop of them runs about six times faster.
- AArch64 and AArch32 guests on an x86-64 host: scalar floating point that called the instruction
  interpreter each time runs as host instructions when the result is exactly the guest's, and
  through the exact interpreter otherwise: fused multiply-add (`FMADD`, `FMSUB`, `FNMADD`, `FNMSUB`,
  on a host with FMA), `FRINT*`, `FMAX`/`FMIN`(`NM`), `FNMUL`, the conversions to an integer with a
  rounding mode (`FCVTZU`, `FCVTMS`, `FCVTAS` ..), `UCVTF` from a 64-bit register, and all of VFP's
  arithmetic in AArch32 programs. A loop of `d = d * a + b / i` runs about four times faster, and
  one of floor, round, fmax and integer conversions about nine times.
- AArch64 and AArch32 guests on an x86-64 host: a flag-setting instruction (`CMP`, `ADDS`, `SUBS`,
  `ANDS` ..) is one host instruction whose flags are written to N, Z, C and V directly, and a
  condition that follows it, in ARM, Thumb (IT blocks) or AArch64 code, is one host compare and
  branch or conditional move. Loops of compares, selects and carries run 10% to 40% faster;
  translations kept from earlier versions are made again.
- AArch64 guests on an x86-64 host: a scalar floating-point result (`FADD`, `FSUB`, `FMUL`, `FDIV`,
  `SCVTF`, `FMOV` ..) is written to its register with one host instruction, where the eight host
  registers that hold guest vector registers were stored and reloaded twice: loops of double
  arithmetic run three to nine times faster.
- AArch64 guests: the SHA-256 instructions (`SHA256H`, `SHA256H2`, `SHA256SU0`, `SHA256SU1`) run as
  the host's own SHA extensions on an x86-64 host that has them (and as the same instructions on an
  AArch64 host) instead of a call into the instruction interpreter each: a loop of them runs about
  eight times faster; this is what Android's `system_server` spends installing an APK.
- AArch64 guests on an x86-64 host: fused multiply-add (`FMLA`, `FMLS`, also by element), `FMUL` by
  element, `FMAX`/`FMIN`(`NM`), `UCVTF`, `FCVTZU` and the fixed-point conversions run as host vector
  code under the same exactness guard; the widening adds, subtracts and absolute differences, the
  narrowing high halves (`ADDHN` ..), the accumulating, rounding and inserting shifts (`USRA`, `URSHR`,
  `SLI`, `SRI` ..), the saturating narrowings of 8- and 16-bit elements (`SQXTN`, `UQSHRN` .., with
  FPSR.QC) and the comparisons with zero are translated instead of interpreted. Loops of them run
  twenty to forty times faster.

- The translations kept between runs are held to one budget for the whole cache directory, a tenth
  of the room its disk has (64 MiB to 4 GiB), instead of 64 MiB a program: the least recently used
  programs' files go first, and a whole Android system's (about 400 MB) is now kept.
  `--debug translation-cache-limit=BYTES` fixes the budget.

- The translations ARM guests keep between runs (AArch64 and AArch32 on the Linux x86-64 worker)
  are now a file an instance maps and takes blocks from as it comes to them, instead of one it reads
  whole and rebuilds: opening it takes well under a millisecond whatever its size, and a block that
  is never run is never read. A block's record is packed (0.6 KB instead of 1.6 KB; the code is as
  before), and the instance's pool no longer loses blocks it holds, which made it translate them
  again. A save keeps within the cache directory's budget by leaving out the blocks that were used
  least, instead of dropping the whole file (and the one before it) when it was over; blocks no
  later run used go after one to three saves; files of other builds of vmia go an hour after their
  last use; and `vmia stop` waits for the file while it is being written (up to 60 s) instead of
  ending the instance after 10 s with nothing kept. For an arm64 ReDroid 10: the file after a cold
  boot is 1.9 GB instead of 3.1–3.7 GB, a boot with it translates 0.27–0.31 million blocks anew
  instead of 0.54–0.83 million (nearly all of them 32-bit ARM code, whose translations still depend
  on where a library is mapped), and the file is there for every boot instead of every other one,
  steady at 2.3–2.4 GB, or at the budget when that is less. In three sets of boots run in turn on a
  4-core x86-64 VM that other work kept busy (load 2.5 to 16), boots with the file took 56–57,
  42–70 and 50–57 s, and the boots without it next to them 62, 62–100 and 55–69 s: single runs
  differ by more than the two kinds do, so the gain (14% in the last set) is a direction, not a
  measure. Translations kept by earlier versions are made again
  (`runtime/refactor/30-persistent-translations.md`, section 14).

- AArch64 guests on the Linux x86-64 worker keep their translated code across the address space's
  changes that hold no code: unmapping, protecting or discarding memory that is not executable (a
  Java heap's, all the time) no longer makes every block read its code again, and reading the code
  of a mapped file asks the file only for its size, not a full `stat` (tmpfs counted a sparse file's
  pages for it under its lock). An arm64 ReDroid 10 boots cold in 57–58 s instead of 69–94 s (interleaved runs, 4-core x86-64 VM).
  Publishing a translation to the instance's shared pool takes no lock (the code is generated in
  the publisher's own memory and copied in at a place taken with a compare-and-swap; only saving
  the pool locks it), and a tmpfs file's size is read without the file system's lock, as Linux's
  `i_size_read` does: on 4 cores the instance's processes no longer wait for one another there.
  A library's translations no longer depend on where a process maps it: code that computes an
  address from the PC (ADR, ADRP, literals, return addresses) is translated to compute it where it
  runs, and the shared pool keeps it by file and offset, so each library is translated once for the
  whole instance and the kept translations serve the next boot, wherever the libraries land. An
  arm64 ReDroid 10's kept translations shrink from 3.7 to 2.3 GB, and a boot with them takes 53–63 s
  instead of 81–91 s (a cold boot is unchanged, 48–54 s; interleaved runs, 4-core x86-64 VM).

- An instance whose processes all sleep no longer wakes the host: each process's snapshot thread
  woke a hundred times a second, which on an idle Android was most of its CPU.

- `vmia stop` keeps the translations the instance shared for the next run of its program, as an
  instance whose first process exits does (Linux): the first process saves them, then ends as by
  SIGKILL. A first process that does not end within 10 seconds is killed as before.
- Binder finds a thread's next work as Linux's driver does, from per-process and per-thread
  queues, instead of scanning the instance's tables on every read: a round trip between two
  processes takes about a third of the CPU time it did. One-way calls that waited for a node's
  previous call now come in the order the earlier buffers were freed, as on Linux.
- The play.wisp.me page and the installers it serves are deployed from release tags, the same
  version as the archives, no longer from `main`.
- Threads that use their own AF_UNIX socket pairs, or `pread`/`pwrite` one file, no longer queue
  behind each other: a stream's send and receive take only their sockets' own locks, and a
  positioned read or write asks the host nothing but the transfer (4 threads on a 4-CPU Linux
  host: socket pairs about 3 times, the file about 1.5 times faster than before).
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
- `vmia.mjs` has `programMemory`: how much memory the wasm32 programs that run now have, and how much they
  may have. It is apart from the kernel's memory, which was all that an embedder could see.

### Fixed

- `vmia-mt.wasm` and `vmia-aarch64-mt.wasm`: a thread could read old contents of memory that another
  thread had just given back, remapped or written for the first time, or, after a fork, bytes the child had
  written. On AArch64 a program that starts and ends many processes could also lose one of them and end
  early (`runtime/refactor/34-wasm.md`, sections 4.0.1 and 4.0.2).
- `vmia-mt.wasm` and `vmia-aarch64-mt.wasm`: a program with several threads, or with a running interval timer,
  could hang or stop the whole instance as it ended (`runtime/refactor/36-scheduler.md`).
- In the WebAssembly modules, a program whose hot code was compiled a part at a time could go on running
  between those parts, slower than it had to; they are now put together (`runtime/refactor/39-aot.md`,
  section 10.25).
- The Node Wisp relay ended with an error when a client it had refused, or was about to, reset the
  connection; and it kept a refused connection's socket for as long as it ran.
- The browser page could stop for half a minute, or for good, while it restored a snapshot lazily: the
  translated code it was downloading had filled the connection that the snapshot comes through.
- WebAssembly: which code is translated while a program runs no longer depends on how soon the shipped
  translations arrive. On a slow first visit the page's shell never had its line editor translated.
- After a lazy restore, a forked process reads memory that is stored in the root pack or in an earlier snapshot,
  and `madvise` that is refused, or that is of a shared mapping, no longer loses what was not loaded yet.
- A session saved in the browser page with a program that draws through the GPU opens on a Mac too. The
  default GPU baseline (`--gpu-caps virgl-es30-bc`) promised programs uniform blocks of 64 KiB, and
  browsers have 16 KiB there: `restore failed (-95): the programs were told of a GPU that can do more
  than the one here`. Sessions saved before must be saved again.
- A page that runs from a snapshot or a root file system read lazily over HTTP no longer ends when one
  request fails: it is made again, for up to five minutes.
- In Safari the page's programs no longer stop when they wait for one another on several cores: its
  `Atomics.waitAsync` does not wake a worker that has nothing else to do.
- On the browser page's desktop a program finds the display mode 1280x720 however small the page is, as on every
  monitor: a game that asks for it no longer ends with an error on a laptop. A window larger than the page is shown
  whole, smaller, where its edges were cut off.
- A key held down reaches a graphical program once, not again at each repeat of the browser's or macOS's, and
  is let go of when the page's desktop loses the keyboard: a character no longer walks on by itself.
- A snapshot of a program that was itself restored lazily holds the memory it has not loaded yet, read from
  where it is stored, without loading it first. From a session restored from an address (`?restore=`) that
  memory was left out without a word: the restored programs found zeros. Such a snapshot is complete by
  itself; one that names the first instead is made on request (`vmia.snapshot({incremental: true})` in JavaScript;
  `runtime/refactor/11-snapshot.md`, "恢复之后再存").
- On Linux, a snapshot of several processes restores from an `http://` or `https://` address: the processes read
  from one connection and got each other's bytes, so that the restore failed. And memory whose mapping the
  program changes while its bytes are on the way (`mprotect` after `restore --lazy`) no longer reads as zeros.
- `vmia.wasm` restores without `--lazy` from a source that answers later (`snapshotSourceAsync`), and lazily where
  that source's program has shared memory; both failed.
- After a restore, a new pipe no longer gets the number of one that was restored: a second snapshot took the
  two for one.
- In the browser page with `?gpu=webgl2`, drawing to one slice of a 3D texture arrives; it was lost.
- WebAssembly code made ahead of time (`--aot`) reads and writes a program's segment registers where they
  are; it was off by four bytes. Images made before must be made again.
- 32-bit Windows programs that start threads under Wine: `arch_prctl(ARCH_SET_FS)`, `ARCH_SET_GS` and a
  thread's `CLONE_SETTLS` leave the null selector in the register, as on Linux, so a later
  `set_thread_area` no longer moves the base they set.
- A multithreaded program that uses Syscall User Dispatch, as Windows programs under Wine 11 do, no longer
  ends with a segmentation fault at random when another of its threads maps or unmaps memory. A selector
  byte that is neither ALLOW nor BLOCK now ends the program with SIGSYS, as on Linux, and `prctl` takes and
  refuses the same ranges and selector addresses as Linux.
- On Linux hosts, `vmia` says what to raise when the host refuses an instance another thread or process:
  the limits of the container or service, of the user and of the machine. It said only "Resource
  temporarily unavailable" when it could not start, and nothing when a program inside met the limit.
- Threads of one program that open, create and list files under the same directories at once no longer
  get `ENOMEM` or `ENOTDIR` now and then, nor a directory that was just made reported missing
  (`runtime/refactor/18-path-resolution.md`, section 3).
- On x86-64 Linux hosts a program whose threads signal one another no longer hangs now and then at
  100 % of a CPU: an interruption that came late could make every later wait of a thread start again
  for ever (`runtime/refactor/05-engine.md`).
- In WebAssembly, a process that shares memory with another after a fork could read bytes from before a
  system call wrote them (the status of `wait4`, what `read` returned), or from before its own write
  through another pointer; a script run by `apk` could die of signal 11 by it
  (`runtime/refactor/34-wasm.md`, section 4.0).
- wasm32 programs use every page again that they unmapped. Beyond 256 separate free regions the pages were
  lost, so a program that allocates much, above all with several threads, grew until its memory was full.
  Programs have to be linked again with the SDK (`runtime/refactor/54-native-wasm-guest.md`, section 2.9).
- In WebAssembly, the memory of a wasm32 program is given back when the instance ends, no longer only when the
  embedder lets go of the `Vmia` object.
- macOS programs on Linux hosts: a system call that a signal handler runs at the end of returns to the program
  as it does without one. A failed call looked successful (a write to a closed pipe returned -32), a
  successful one could look failed, and an interrupted one could hang. `SA_RESTART` starts again the calls
  it does on macOS.
- macOS programs: one `ulock_wake` wakes one waiter, whether or not it waits with a timeout; on Linux
  hosts `ulock_wait` and `ulock_wake` report an error as macOS does (errno with the carry flag) unless
  the caller asked for the other form.
- AArch64 programs on an Intel Mac: a child process no longer finds zeros in memory its parent wrote
  (a shell's commands ended with a segmentation fault), and a snapshot no longer leaves such memory out.
  Snapshots of AArch64 programs on AArch64 Linux hosts could leave out memory in the same way.
- An arm64 macOS program on an x86-64 Linux host that returned from a signal handler found 0 in `x0`
  where the interrupted code had its value. A read past the end of a mapped file is now `SIGBUS` there.
- The `--debug` switches of the AArch64 translator (`ir-jit-exits` and others) are accepted on x86-64
  Linux hosts, as documented.
- `tee` and `splice` between two pipes, `splice` from a pipe and to one take the pipes' own locks: beside a
  reader or a writer in another process they could skip or repeat bytes. A read or a write of a pipe no
  longer takes the lock all pipes of the instance share to ask for the pipe's capacity, and a pipe keeps
  a page for its next message: four processes with pipes of their own at once take about 1.5 times as
  long as one alone, where it was 2.2 (4 vCPUs).
- A signal no longer makes `futex` wakes and requeues fail with `EINTR` on Linux x86-64: the wake was
  not made, and its caller took it for done. An Android instance's zygote waited for good for one of
  its own threads when a process of its ended just then, and no application started any more.
- Closing a descriptor of `/dev/binder` sends the process's threads back from their reads, as Linux
  does. `am instrument` in an Android instance finished its work and then never exited.
- The output of `vmia exec` ends when its process does. A process the instance's first process forked
  at that moment (Android's init starting its services) inherited the command's standard streams on
  Linux, and a caller that read them through a pipe waited for as long as that process lived.
- An instance no longer stops for good when one of its processes ends while another passes a
  file descriptor over Binder: the transaction held the Binder lock while it asked the instance's
  broker for the file, and the broker, taking in the dead process, waited for that lock. `vmia stop`
  of a running Android (ReDroid) instance hung on it. A transaction's files are now taken,
  installed and let go of outside the lock. The same wait could happen, and no longer does, where
  a tmpfs mount goes (`umount`, or the last process of a mount namespace ending) while another
  process ends (`runtime/refactor/13-broker.md`, section 3.1).
- AArch64 and AArch32 guests on an x86-64 host: a condition tested after a vector register was set
  to zero since the comparison, as in `cmp; movi v0.2d, #0; csel`, took the wrong side. ReDroid
  10's `keystore` crashed on it (a null pointer read in `authToken2HidlVec`).
- AArch64 and AArch32 guests on an x86-64 host: a store to a page that mprotect had just made
  read-only, or an access to one just unmapped, went to the host's page instead of raising SIGSEGV
  (and could end the worker); and code in a private mapping of a file, changed through a shared
  mapping of the same file made after it first ran, kept running as it was.
- A thread waiting in a system call no longer spins at full CPU after a signal it blocks was sent to
  its process (a child's SIGCHLD, for one): the wait answers the interrupt and passes the signal on
  to a thread that takes it, as Linux's `recalc_sigpending` does. Android's installd hung so during
  `pm install`.
- An instance no longer hangs when a process with a mount namespace ends while another process is in
  a tmpfs operation that calls the broker: the broker leaves the release of the namespace's tmpfs
  binds to the next process that takes the store's lock instead of waiting for it.
- AArch64 programs on the Linux x86-64 worker keep their translations for the next run of the same
  program, as x86-64 programs do: before, they were never saved or loaded. Their shared translation
  pool also grows to a whole Android boot (it filled early and each process translated again).
- A forked process that made a mount namespace of its own and forked again no longer frees a
  directory bound in its parent's namespace: the child gave back holds its parent had taken, and the
  directory's name came to stand for the next file made (Android's zygote then failed with
  `fs_prepare_dir failed on /mnt/user/0`).
- A process that changed its uid reads its own `/proc/self/fd/N` again, as Linux lets it
  (`proc_fd_permission`); Android's linker failed to name each library it loaded in zygote and
  surfaceflinger. A FUSE file system without `default_permissions` no longer checks search
  permission on a lookup, as Linux does not.
- AArch64 programs on an x86-64 Linux host (the cross path) run every floating-point, Advanced
  SIMD, AES, SHA-1, SHA-256, PMULL and CRC32 instruction the guest's CPU model advertises: before,
  some 350 kinds of them (`UADDLV`, `SHLL`, the narrowing and saturating shifts, `FCVTN`, `FRECPE`,
  ...) ended the program with `SIGILL`, Android 10's `ipconfigstore` and `surfaceflinger` among
  them. They compute what the Arm architecture says, FPCR's rounding modes, flush-to-zero, default
  NaN and FPSR's flags included, except the scalar arithmetic the host does itself (round to
  nearest, no FPSR flags; `runtime/refactor/90-known-defects.md`); unallocated encodings raise
  `SIGILL` as on the CPU.
- The wasm32 musl SDK (`runtime/tools/build_guest_musl_sdk.py`) builds its `libc.a` from the whole
  upstream musl 1.2.5 release, not from the part of musl that Zig bundles: static programs that use
  `strcasecmp`, `strncasecmp`, `bzero`, `abs`, or `setjmp` and `longjmp`, link again. The SDK also builds
  with Zig 0.17.1 (Clang 22).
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
  Chromium once processes could open more than 4096 descriptors. These tables take memory only as
  they are used: an instance's start no longer clears them, which made a `busybox sleep` instance
  take about 22 MB (proportional set size) where it now takes about 10 MB.
- A guest process's descriptor table now grows as Linux's does, up to `fs.nr_open` (`1 << 20`),
  and `RLIMIT_NOFILE` starts as the limits `vmia` itself was started with (soft 1024, hard 524288
  where the host has none), so a program can raise its soft limit to the hard one and open as many
  descriptors as on Linux: the table was a fixed 4096 with both limits at 4096, and Wine's server,
  which keeps a memfd for each section a Windows process maps, ran out under Chromium (Bambu
  Connect stayed on its spinner). `/proc/PID/limits` and `FDSize` say so; on macOS the Darwin
  guest keeps 4096.
- A process started with `posix_spawn` or `vfork` and `execve` keeps its `RLIMIT_NOFILE` soft limit,
  and `prlimit` of another process's `RLIMIT_NOFILE` takes effect there from its next system call,
  as on Linux, on every host (the WebAssembly worker's too): such a process could open only 1024
  descriptors (or its old limit) while `getrlimit` said more. `prlimit` also takes the id of any
  thread for its process, the caller's own threads included, where it said `ESRCH`, and reads and
  sets the limits of a child that has ended but not yet been waited for, as Linux does (it said
  `ESRCH`, or `EPERM`).
- A restored process has the resource limits it had when the snapshot was taken, its
  `RLIMIT_NOFILE` no higher than the restoring `vmia` itself was given, a limit another process
  had just set with `prlimit` included: its hard limit came back as 524288 and its other limits as
  unlimited.
- A soft `RLIMIT_NOFILE` of 0 gives no descriptor, as on Linux (`open`, `dup` and `pipe` fail with
  `EMFILE`, `F_DUPFD` with `EINVAL`, `dup2` with `EBADF`): it was read as no limit at all. A process
  at `{0, 0}` (as OpenSSH's sandboxed preauth child sets it) or `{0, 5}` keeps those limits through a
  snapshot: the restore refused the first as damaged and gave the second `{5, 5}`.
- `SCM_RIGHTS` refuses a message with `ETOOMANYREFS` only when the sender's user already has more
  files in flight than its soft `RLIMIT_NOFILE`, as on Linux: the message's own files were counted
  too, so a process at a soft limit of 1 could not send two in one message.
- `fork` from a `vfork` child that shares its parent's descriptors fails with `ENOMEM` when there is
  no memory for its own copy of them, as on Linux: the new process went on with no descriptors.
- `readlink` of `/proc/PID/fd/N` names most files vmia makes as Linux does (`/etc/hosts`,
  `/etc/resolv.conf`, `/proc/version`, `/sys/devices/system/cpu/online`, and the files of a process's
  directory by its pid: `/proc/PID/status`, `oom_score_adj`, `uid_map`, `fdinfo/N`): it said
  `anon_inode:[fd-3]`, so a program that finds a file's path through `/proc/self/fd`, as Wine does,
  could not. Files of `/proc/net` and `/sys/class/net` are still named by those directories, where
  Linux names them by `/proc/PID/net` and `/sys/devices`, and a file another process passed or a
  restore made again still has no name.
- An `AF_INET6` UDP socket now takes an IPv4 address in `connect`, `sendto` and `sendmsg` as its
  IPv4-mapped address (`::ffff:a.b.c.d`), as Linux does (`IPV6_V6ONLY` still refuses it): vmia
  refused it with `EINVAL`, so glibc's `getaddrinfo`, which tries such a connection to sort its
  answers, put every IPv6 address before the IPv4 ones even on a host with no IPv6 route.
- The `/etc/hosts`, `/etc/resolv.conf` and `/etc/hostname` vmia makes for the guest (and the GPU
  manifests it provides) can now be passed to another process with `SCM_RIGHTS`, as any open file
  can on Linux, the two sharing its offset (as a process and its `fork` child, or the program it
  `exec`s, now share the offset of these and of procfs's and sysfs's files): `sendmsg` refused
  them with `EOPNOTSUPP`, and Wine's server then killed the Windows process that had opened its
  `hosts` file (a Chromium network service).
- `open` with `O_CREAT` (or `O_TMPFILE`) while a process has as many descriptors open as its
  `RLIMIT_NOFILE` allows now fails with `EMFILE` and makes no file, and `open` of a missing name
  there is `EMFILE`, not `ENOENT`, as on Linux: the file used to be made first, so each anonymous
  mapping Wine's server failed to make for want of a descriptor left an empty temporary file behind.
- A snapshot (`vmia snapshot`, the browser page's Save) keeps the bytes of memory that allows no
  access: a mapping written and then `mprotect`ed `PROT_NONE`, or the part of a reservation that
  was used and made `PROT_NONE` again, read as zeroes after the restore, where Linux keeps them.
  Only the pages the host holds are saved, so a terabyte reservation still costs nothing to save.
- `mremap` growing a private mapping of a file reads the file in the grown part, as Linux does, in
  WebAssembly (`vmia.wasm`) and for a file of a rootfs pack on Linux: it read zeroes there, whether
  the mapping grew in place or moved.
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
- In the threaded module for AArch64 guests (`vmia-aarch64-mt.wasm`), a thread that moved to
  another worker no longer chains into blocks the worker it left has since freed.
- `vmia.wasm`: `--debug jit-budget` takes only a whole decimal number of MiB from 0 to 4096; any
  other value (`-1`, `0x10`, `64M`, one too large) is refused with status 2 and a message, where it
  was read as another budget (`-1` as none at all, `0x10` as the default).
- In the threaded modules (`vmia-mt.wasm`, `vmia-aarch64-mt.wasm`), a `fork`, `munmap` or `execve`
  on one thread of a process while another thread made code no longer reads or writes the
  process's jump table after it was freed, and no thread reads a jump table another worker let go
  of; code made while another thread unmapped or remapped it is no longer kept, and a worker
  without memory for its own block cache no longer shares worker 0's.
- An unknown `--debug` switch, one without the value it takes, or one with a value not of its
  switch's format (`gdb=abc`, `gdb=99999999`, `translation-cache-limit=abc`, `aot=bogus`,
  `window=bogus`, `shadow-banks=abc`) ends `vmia` with status 2 (a command line it does not
  understand), where it was 125 or the value was taken as the default or ignored. `--debug aot-jit`
  without a value (the default threshold) is taken, where it was refused.
- `--debug shadow-banks=COUNT[:BYTES]` out of its range (COUNT 2 to 256, BYTES 16528 to 64 MiB)
  ends `vmia` with status 125 and says so (on Linux, macOS and Windows x64), where the engine
  ignored it.
- In `vmia-mt.wasm` and `vmia-aarch64-mt.wasm`, a thread that maps, protects or unmaps memory no
  longer makes the process's other threads die of a false SIGSEGV or SIGBUS, two threads' first
  writes to fresh memory no longer lose one of them, and such a thread no longer leaves the other
  threads' hot code interpreted (10 to 80 times slower) for the rest of the run.
- In `vmia-mt.wasm` and `vmia-aarch64-mt.wasm`, a thread of a process whose other thread forks
  no longer loses what it writes to memory the fork shared with the child (seen as a call
  returning to an earlier return address, `mmap` "returning" 0): the fork waits until the
  process's other threads are out of guest code, keeps them out until it returns and then makes
  them drop what they had translated; the memory is still shared copy-on-write, not copied.
- In `vmia.wasm` and `vmia-mt.wasm`, what a process writes after a fork made with `clone3` (glibc's
  `posix_spawn`) is no longer seen by the child.
- In the browser page, Node and `--debug interp`, `int n` for a vector a 64-bit process may not
  use reports the kernel's error code (`n << 3 | 2`), `int 4` is SIGSEGV after the instruction and
  `icebp` is SIGTRAP, as on Linux. Wine reads that error code (`dlls/ntdll/unix/signal_x86_64.c`,
  `segv_handler`): with 0 its `is_privileged_instr` made every `int n` an
  `EXCEPTION_PRIV_INSTRUCTION`; now its `handle_interrupt` runs `int 0x2e` in 64-bit code as an NT
  system call (from wine-12.0-rc1, Wine commit 258e93697d; wine-10.0 and wine-11.0 raise
  `EXCEPTION_ACCESS_VIOLATION`), `int 0x29` as `__fastfail`, `int 0x2c` as an assertion failure
  and `int 0x2d` as a debug service, as on Linux itself.
- On every engine, a LOCK prefix before `int n`, `int3` or `icebp` is SIGILL, and an instruction
  longer than 15 bytes SIGSEGV (#GP with error code 0), as on the CPU; the shadow engine ran a
  locked `int n` or `icebp` as if unlocked, and a too long instruction was SIGILL. Prefixes the
  CPU ignores no longer change anything: `int3` after two segment prefixes, one of them FS or GS,
  no longer ends vmia with SIGTRAP, an FS prefix, a REX and another segment prefix before an
  instruction no longer end it with "translation failed", and REX prefixes one after another are
  one instruction's (SIGILL in the browser page, Node and `--debug interp`).
- On every engine, an instruction is measured before it is checked, as the CPU does: one longer
  than 15 bytes is SIGSEGV (#GP) also where its opcode is one the CPU refuses (SIGILL before), and
  one cut short by memory that cannot be executed is the page fault at the first byte that cannot,
  with Linux's `si_code` and error code (the shadow engine gave SIGILL, the browser page, Node and
  `--debug interp` always `SEGV_MAPERR`). An instruction that goes on into another executable
  mapping runs on the shadow engine (SIGILL before), and the interpreter no longer keeps faulting
  there once that page has been made executable. `8F` followed by what would be an XOP prefix is
  measured as the guest's CPU vendor does: POP r/m (SIGILL) on Intel's, XOP on AMD's (it was XOP
  on both). Translations made ahead of time for the browser page by an earlier build are not used
  (the translator's digest changed).
- Passing a directory over an AF_UNIX socket (`SCM_RIGHTS`) no longer fails with `EOPNOTSUPP`
  when the root is a rootfs pack, an overlay (`--upper`, as in `vmia shell`) or immutable: Wine's
  wineserver sends one, so Wine did not start there (`Protocol error: sendmsg: Not supported`).
  The receiver shares the sender's directory position, also for a host directory on Linux.
  Such a directory removed or renamed before it is sent still arrives (a removed one as Linux
  gives it: `getdents` says `ENOENT`; one renamed between the send and the receive arrives so
  too, where Linux still gives the directory), a program `posix_spawn` starts no longer dies of
  SIGSEGV when it inherits a removed one, `F_GETFL` and `F_SETFL` on such a directory give and
  change what Linux's do, `O_ASYNC` included (never set: a directory has no signal-driven I/O; also
  in `vmia.wasm`), opening one for writing, with `O_TRUNC` or `O_CREAT` is `EISDIR` and with
  `O_DIRECT` `EINVAL` (`EISDIR` before `EROFS` on any read-only root), two processes reading one
  such directory while names come and go read each remaining name once, none reads a name removed
  before another read it again from the start, and several reading it from the start at once no
  longer slow each other down many times over. `F_SETFL(O_ASYNC)` no longer sets `O_ASYNC` on an
  eventfd, a timerfd, a signalfd, an epoll file or a file of `/proc`, and `FIOASYNC` there is
  `ENOTTY`, as on Linux. A snapshot of a process part way through listing such a directory
  reads on from there, each name once.
- On Linux x86-64, a guest whose code jumps into code it mapped at an address of its own above
  vmia's arena (`0x5000_0000_0000`), or writes and runs code there, no longer ends with vmia's own
  SIGSEGV (or hangs): Wine 12 maps a Windows program's image there, and Bambu Connect (an Electron
  app) ended so while it started. A jump there into memory that is not executable is now
  the guest's SIGSEGV, as on Linux.
- Mount namespaces go with the processes in them: before, each `unshare(CLONE_NEWNS)` of a
  process that then ended kept its namespace for ever, and after about 125 of them no process could
  make one (`ENOSPC`); Android's Zygote does one for every app it starts, so apps stopped starting.
- A mount namespace holds 64 mounts made at run time and a process 96 mounts in all (were 32 and
  48): Android's app namespaces have about 31 before Zygote binds `/storage` into them, and that
  bind failed with `ENOSPC` now and then.
- Linux host: a process killed while it was reaping a child (a cgroup's processes killed together)
  no longer leaves that child alive forever in the process table and in `cgroup.procs`; Android's
  init no longer waits out its 200 ms retry window after such a kill.
- An overlay root (`--upper`, a rootfs pack written to): `chmod` of `/proc/self/fd/N` for an `O_PATH`
  descriptor of a directory changes the directory, as bionic's `fchmodat(AT_SYMLINK_NOFOLLOW)` does it
  (it failed with EBADF, and Android's libprocessgroup could not set up `/acct`).
- x86-64 guests on Linux: a thread that unmaps its own stack and then exits (Android's bionic
  `pthread_exit`) no longer crashes vmia; `setpriority(PRIO_PROCESS, tid)` now sets that thread's
  nice value, as on Linux (an FS- or GS-relative operand with a 32-bit address size: below);
  `mmap` takes a free address hint below vmia's own arena;
  `vm.mmap_rnd_bits`, `vm.mmap_rnd_compat_bits` and `kernel.randomize_va_space` are there on every
  host; a thread created without `CLONE_FILES` uses its own descriptor table for `mmap`, `fork`
  and `exec`.
- Linux: a fork by a thread with a descriptor table of its own no longer closes, in the child,
  what only the process's table held as if the parent closed it (Android's debuggerd ended the
  Binder services of the process it dumped); without `CAP_SYS_NICE` a thread may lower its nice
  value as far as `RLIMIT_NICE` allows. With these, Android 10 (ReDroid, x86-64) boots to
  `sys.boot_completed` on the Linux shadow engine.
- On Linux and macOS, a guest thread no longer starves for one of a process's kernel locks while
  another thread lets it go and takes it again in a loop (a thread that mounts and unmounts beside
  one that opens files hung on a busy many-CPU host): a waiter that keeps losing it is handed it.
- Opening `/proc/self/exe` or `/proc/self/fd/N` gives a new open file description, as on Linux:
  a second open of the running program no longer starts reading where the first left off.
- A vfork child's `execve` of a program on a `tmpfs` the guest mounted no longer ends in `SIGSEGV`.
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
- Android's Binder (`/dev/binder`) now carries every kind of file that `SCM_RIGHTS` carries:
  a transaction that passes `/dev/null`, an eventfd, an epoll or a TCP or UDP socket no longer
  fails as a whole, so Android's `cmd package list packages </dev/null` no longer ends with
  "Failed transaction".
- `mmap` of `/dev/zero` gives anonymous memory, and a mapping the descriptor's access mode does
  not allow (a shared writable mapping of a read-only file, any mapping of a write-only one) fails
  with `EACCES`; a system call's copy past the end of a private file mapping fails with `EFAULT`,
  as with a shared one.
- AF_UNIX sockets keep `SO_DEBUG`, `SO_REUSEADDR`, `SO_DONTROUTE`, `SO_BROADCAST`, `SO_KEEPALIVE`,
  `SO_OOBINLINE` and `SO_NO_CHECK` as set (and in snapshots), and `SO_SNDBUFFORCE`/`SO_RCVBUFFORCE`
  need `CAP_NET_ADMIN`; `SCM_CREDENTIALS` naming a process that does not exist fails with `ESRCH`.
- A guest no longer crashes vmia when one thread opens a path while another unmounts the file
  system it is on.
- `RLIMIT_MEMLOCK` is enforced: `mlock`, `mlockall`, `mmap` with `MAP_LOCKED` and growing a locked
  mapping fail as on Linux for a process without `CAP_IPC_LOCK`; `mlock` of `PROT_NONE` memory fails
  with `ENOMEM`.
- `sendfile` copies until the source file ends (a file sent to itself grows as Linux's does), and
  refuses a negative count and a directory with `EINVAL`.
- A path through a directory that does not exist fails with `ENOENT` even when `..` follows it
  (`/missing/../tmp`); `truncate` and `ftruncate` clear the set-user-ID bit on in-memory files;
  `getdents` with a buffer that is only partly writable fails with `EFAULT`; `lseek(SEEK_END)` on
  `/proc` files fails with `EINVAL`; a write to `/proc/self/uid_map`, `gid_map` or `setgroups` ends
  at a NUL.
- `mount(2)` takes mount points of up to 255 bytes, not 63; `socket` and `socketpair` refuse an
  unknown family (`EAFNOSUPPORT`), type or flag (`EINVAL`) as Linux does, and a raw socket wants
  `CAP_NET_RAW` and a protocol.
- A blocking `read`, `write`, `ioctl`, `sendfile` or `splice` that another thread's `close` races
  keeps working on the file it started with, as on Linux.
- A `write` to an in-memory file by a process without `CAP_FSETID` clears its set-user-ID bit (and
  set-group-ID where group execute is set), as `truncate` does; `tee` and a `splice` between two
  pipes move their bytes under both pipes' locks, so a reader beside them sees none twice or out of
  order; a `read` of a pipe takes all it holds, not 64 KiB at most.

### Known limitations

- macOS is compiled only: run by CI on GitHub's hosted macOS runners (virtual machines), not yet on
  a user's own Mac; no window (`--gui`) and no GPU (`--gpu`).
- Linux AArch64 and Windows ARM64 archives are checked for contents only, not run.
- On Windows, CI runs the worker without the default AppContainer sandbox.
- VMIA is not a security boundary: the guest runs with the user's own permissions.
- Process creation is slow (fork about 10 times, fork and exec about 20 times native on Linux).

[Unreleased]: https://github.com/beordle/vmia/commits/main
