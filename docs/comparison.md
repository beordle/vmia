# How VMIA compares

Several projects run Linux programs somewhere unusual, and others save running Linux processes.
This page lists what each one says about itself, next to what VMIA does. Each cell about another
project comes from the page cited for it, as fetched in December 2026. A dash means that the page
does not say. It does not mean that the project lacks the feature. Corrections are welcome.

VMIA's own cells come from the [capability matrix](../tests/matrix/CAPABILITY_MATRIX.md),
[SECURITY.md](../SECURITY.md) and runs recorded in this repository.

## At a glance

| Project | How it runs Linux programs | Guest kernel or VM? | Runs in a browser | Hosts | Guest ISA | Save a running process and resume it elsewhere | Security boundary |
| --- | --- | --- | --- | --- | --- | --- | --- |
| **VMIA** | Binary translation and Linux system calls implemented in user space | No | Yes (Chromium, in Node.js too) | Linux, Windows, WebAssembly; macOS early (tested on GitHub's macOS runners, not yet on a user's own Mac) | x86-64, AArch64 | Yes, between Linux x86-64, Windows x64 and WebAssembly, checked on every push to `main`; **alpha** | **No**; trusted code only ([SECURITY.md](../SECURITY.md)) |
| WebVM / CheerpX [1][2] | x86-to-WebAssembly JIT and a Linux syscall emulator | No | Yes | Browser | 32-bit x86 [2] | — | "Safe, sandboxed client-side execution" [1] |
| v86 [3] | Emulates an x86 PC: CPU and hardware, x86-to-wasm JIT | Yes, the guest boots its own OS | Yes | Browser | x86 | Saves and restores emulator state [3] | — |
| container2wasm [4] | Runs a Linux kernel on an emulated CPU (Bochs, TinyEMU, QEMU), then runc | Yes | Yes | Browser, WASI runtimes | x86_64, riscv64, AArch64 | — | — |
| Blink [5] | x86-64 interpreter and JIT, 150+ Linux syscalls | No | — | POSIX: Linux, macOS, FreeBSD, OpenBSD, Cygwin | x86-64 | — | — |
| QEMU user mode [6] | Generic system call translator, one binary per guest ISA | No | — | Linux, BSD | Many | — | — |
| gVisor [7][8][9] | Application kernel in Go, in user space; Sentry does not pass syscalls to the host | Its own application kernel | — | Linux 5.6+ on x86_64 and ARM64 | — | `runsc checkpoint` / `restore` into a new container; target host must have the CPU features | Yes, that is its purpose |
| CRIU [10][11] | Not a runtime: checkpoints and restores Linux tasks that run natively | No | No | Linux | Native (no translation) | Yes, Linux to Linux | — |
| OrbStack [12] | Lightweight Linux VM with a shared kernel | Yes | No | macOS | — | — | — |
| Lima [13] | Linux virtual machines | Yes | No | macOS, Linux, NetBSD, Windows | — | — | — |
| Docker Desktop [14] | Hyper-V or WSL 2 on Windows | — | No | Mac, Linux, Windows | — | — | — |
| box64 [15] | User-space x86_64 Linux emulator with a dynarec; calls native libc, SDL, OpenGL | No | — | Linux on ARM64, RISC-V, LoongArch | x86_64 | — | — |
| FEX [16] | x86 emulation; forwards OpenGL, Vulkan and similar calls to host libraries | No | — | Linux on ARM64 | x86, x86-64 | — | — |

Privileges: CRIU's own documentation says that running it as non-root "requires criu at least to
have CAP_SYS_ADMIN or CAP_CHECKPOINT_RESTORE" [11]. VMIA needs neither. It runs as the invoking
user, on every host.

## Where VMIA is different

- **One process, several host OSes.** All hosts share the same snapshot format and the same Linux
  semantics in `core/`. Every push to `main` moves a running counter between Linux x86-64,
  Windows x64 and WebAssembly in all six directions and checks that it continues with the next
  tick ([`tests/migrate/across.py`](../tests/migrate/across.py)). The Windows side runs on a real
  Windows machine, as a service in Session 0, with the engine-test build of the worker, which
  runs without the AppContainer sandbox (as `--sandbox none` does); the default sandbox that users
  get is not exercised there. The browser check (check H, `tests/web/run.sh`) restores a session
  saved by the page natively on Linux, without `--root`. macOS is early: its universal `vmia` is
  tested on GitHub's macOS runners (VMs), not yet on a user's own Mac. The development suites run on an M1 Max, where
  [`moon run vmia:live-cross-migrate`](../tests/matrix/cross_os_migrate.sh) moves processes between
  Linux and macOS (Apple Silicon and Rosetta) and between WebAssembly and Rosetta by hand; those
  runs are not release checks ([RELEASE_SUPPORT.md](../RELEASE_SUPPORT.md)).
- **No guest kernel and no VM.** Like Blink, QEMU user mode, box64 and FEX, VMIA runs the program
  rather than a machine. Unlike them, it also runs on Windows and in the browser, and it can
  save the process.
- **No privileges.** VMIA needs no root, no capabilities and no hypervisor entitlement, except for
  the optional `hv` engine on macOS.

## Where others are the better choice

- **Untrusted code:** gVisor is designed as an isolation layer, and VMIA is not. To run
  untrusted code with VMIA, put all of VMIA inside a sandbox or VM.
- **Production checkpoint/restore on Linux:** CRIU checkpoints programs that run at native speed. VMIA's
  programs run translated, and process creation is about 10 times (fork) and 20 times (fork+exec)
  as slow as native ([benchmarks](benchmarks.md)).
- **Whole operating systems:** v86 boots real kernels, including old Windows and DOS. container2wasm
  runs a real Linux kernel, so kernel-level behaviour is Linux's own. VMIA implements only
  the Linux interfaces that programs use, and some of them are missing or incomplete
  ([known defects](../runtime/refactor/90-known-defects.md)).
- **Other guest ISAs:** QEMU user mode covers many architectures. VMIA covers x86-64 and AArch64.
- **Games and graphics on ARM Linux:** box64 and FEX call native host libraries such as OpenGL
  and Vulkan.
- **Docker workflows:** OrbStack, Lima and Docker Desktop run a real Linux kernel in a VM and
  support the Docker toolchain. VMIA can run programs from an OCI image
  ([`runtime/tools/vmia_image.py`](../runtime/embed/README.md)). It is not a container engine.

## Sources

1. WebVM README: <https://github.com/leaningtech/webvm>
2. CheerpX overview: <https://cheerpx.io/docs/overview>
3. v86 README: <https://github.com/copy/v86>
4. container2wasm README: <https://github.com/container2wasm/container2wasm>
5. Blink README: <https://github.com/jart/blink>
6. QEMU user space emulator: <https://www.qemu.org/docs/master/user/main.html>
7. gVisor documentation: <https://gvisor.dev/docs/>
8. gVisor installation: <https://gvisor.dev/docs/user_guide/install/>
9. gVisor checkpoint/restore: <https://gvisor.dev/docs/user_guide/checkpoint_restore/>
10. CRIU README: <https://github.com/checkpoint-restore/criu>
11. CRIU manual, `--unprivileged` and NON-ROOT: <https://github.com/checkpoint-restore/criu/blob/criu-dev/Documentation/criu.txt>
12. OrbStack architecture: <https://docs.orbstack.dev/architecture>
13. Lima README: <https://github.com/lima-vm/lima>
14. Docker Desktop: <https://docs.docker.com/desktop/>
15. box64 README: <https://github.com/ptitSeb/box64>
16. FEX README: <https://github.com/FEX-Emu/FEX>
