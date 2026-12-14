<h1 align="center">VMIA</h1>

<p align="center"><b>Save a running Linux process in your browser. Load it on your laptop.</b><br>
Runs on Linux, Windows and macOS (early). No VM. No root. No code changes.</p>

<p align="center">
  <a href="https://play.wisp.me"><b>▶ Try it in your browser</b></a> ·
  <a href="#install">Install</a> ·
  <a href="docs/guide.md">Guide</a> ·
  <a href="https://github.com/beordle/vmia">GitHub</a> ·
  <a href="README.zh-CN.md">中文</a>
</p>

<!-- HERO (30 s): a Python session in the browser -> Download file -> `vmia restore` in a Linux
     terminal -> the variables are still there -> back to the browser. -->

## Save here, load there

1. Open [play.wisp.me](https://play.wisp.me). A real Alpine Linux shell starts in a few seconds.
2. Run something, then click **Download file** (or **Download & stop**). Your browser saves
   `session.vmia-snap`, usually in `~/Downloads`.
3. On your own Linux x86-64 machine:

   ```sh
   curl -fsSL https://play.wisp.me/install.sh | sh
   ~/.local/bin/vmia restore ~/Downloads/session.vmia-snap   # it continues where it stopped
   ```

   The first restore fetches the page's root file system (about 8 MiB) once and checks its
   SHA-256. On Windows x64, in PowerShell:

   ```powershell
   irm https://play.wisp.me/install.ps1 | iex
   & "$env:LOCALAPPDATA\Programs\vmia\vmia.exe" restore "$HOME\Downloads\session.vmia-snap"
   ```

**Share link** uploads the session instead and gives you a link that opens it in another browser
for 7 days. **Load…** (or dropping a file on the page) takes a saved session back, or runs an
x86-64 or AArch64 Linux program you drop in. The macOS release is early: one universal `vmia`,
cross-built on Linux and tested on GitHub's macOS runners (virtual machines), not yet on a user's
own Mac. It restores the page's x86-64 sessions with its x86-64 part, under Rosetta on Apple
Silicon; on GitHub's `macos-15` runner that restore has passed.

## Install

| Where | Command |
| --- | --- |
| Linux x86-64, Linux AArch64 | `curl -fsSL https://play.wisp.me/install.sh \| sh` |
| Windows x64 (PowerShell) | `irm https://play.wisp.me/install.ps1 \| iex` |
| macOS 15 or later, Apple Silicon or Intel | `curl -fsSL https://play.wisp.me/install.sh \| sh` (early: tested on GitHub's macOS runners only, not yet on a user's own Mac) |
| JavaScript: Node.js, browsers | `npm install @vmia/runtime` |

The installers download a release archive from the wisp.me download mirror, or from
[GitHub Releases](https://github.com/beordle/vmia/releases), check its SHA-256 and install `vmia`
into your user directory without administrator rights: `~/.local/bin/vmia`, or
`%LOCALAPPDATA%\Programs\vmia\vmia.exe` (added to your user PATH). `~/.local/bin` is not on every
PATH; the installer then prints the full path to type and the line that adds it. To build from source, see [Build from source](#build-from-source).
They install the newest release; `--version nightly` (`-Version nightly` on Windows) installs the
nightly prerelease of `main` instead. What changed in each release is in [CHANGELOG.md](CHANGELOG.md).

## Why it is different

- **Any program, unmodified.** The whole process is saved: memory, threads, open files, pipes,
  the terminal. It resumes at the instruction where it stopped.
- **No kernel to boot.** The browser page shows a shell prompt in a few seconds
  ([measurements](runtime/refactor/39-terminals.md)). It needs no COOP/COEP headers, so any static
  host can serve it, and one `vmia.wasm` runs both x86-64 and AArch64 programs.
- **Moves between operating systems.** Every push to `main` carries a running process between
  Linux x86-64, Windows x64 on a real Windows machine and WebAssembly, in all six directions, and
  checks that it continues without losing or repeating a step
  ([`tests/migrate/across.py`](tests/migrate/across.py)). The Windows runner is a service: it runs
  the worker without the default AppContainer sandbox (as `--sandbox none` does), so that sandbox
  is not exercised there. Each host keeps its default CPU baseline, with no `--cpu`: WebAssembly
  executes all of the native default, `x86-64-v3-crypto` (AVX2, FMA, AES-NI), though the programs
  it starts itself see `x86-64-v2`, which it runs faster.

## What it is not

- **Not a security sandbox.** The guest runs with your account's permissions. For untrusted code,
  including agent-generated code, run VMIA inside a separate OS sandbox or VM. Snapshots contain
  guest memory and can hold credentials. See [SECURITY.md](SECURITY.md).
- **Checkpoints, not a durable-execution engine.** A process resumes from its last save. Work
  done after it is lost if the machine dies, and effects on the outside world (a request sent, a
  file written outside the guest) are not undone or replayed. Connections to other machines do
  not survive a restore: the program sees them reset and must reconnect.
- **Not a full Linux kernel.** VMIA implements the interfaces programs use; some are missing or
  wrong ([known defects](runtime/refactor/90-known-defects.md)). Some processes cannot be saved,
  for example while a FUSE file system is mounted or an AF_UNIX socket has descriptors in
  flight; `vmia snapshot` then says why and the process keeps running. A guest started with
  `--cpu host` resumes only on the same kind of CPU (`vmia snapshot --same-cpu`).
- **In a browser, the network goes through a relay** (TCP and DNS over a WebSocket, no UDP).
- **Alpha.**

## How it works

VMIA runs unmodified Linux ELF programs as ordinary user processes on Linux, Windows and
WebAssembly (Node.js, browsers), and on macOS in an early release. It translates the guest's
machine code and implements Linux system calls itself, in user space. It does not boot a kernel,
and it does not need a container runtime or administrator rights. All hosts share the
implementation of processes, files, sockets and snapshots. As a result, a snapshot taken on one
host can be restored on another.

**Use case: programs that wait.** An AI agent proposes a patch and asks for approval. VMIA saves
the agent process to a file, so the machine can be released; after approval, the agent resumes
with the patch still in memory, wherever you load it. The
[coding-agent example](examples/coding-agent/README.md) runs offline without a model API key.

<p align="center">
  <a href="docs/blender/README.md"><img src="docs/blender/stack.gif" width="384" height="256" alt="Three rounded tiles separate, twist and stack again beneath a white V. Linux Blender rendered the animation in VMIA on Apple Silicon."></a>
</p>

Linux Blender 4.3 rendered this animation on the CPU inside a development build of VMIA on Apple
Silicon. A test frame gave [identical pixels](docs/blender/README.md#compare-the-renders) on
Linux x86-64, macOS Rosetta and Node.js WebAssembly.

## Build from source

On Linux x86-64:

Install [Zig 0.15.2](https://ziglang.org/download/) (`pip install ziglang==0.15.2` works) and
put it on `PATH`, or set `ZIG=/path/to/zig`. Then run these commands from a clone of this repository
(`git clone https://github.com/beordle/vmia`):

```sh
sh runtime/tools/build_linux.sh dist/native               # writes dist/native/vmia (static, musl)

curl -fsSL -o alpine.tar.gz \
  https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/x86_64/alpine-minirootfs-3.21.3-x86_64.tar.gz
echo "1a694899e406ce55d32334c47ac0b2efb6c06d7e878102d1840892ad44cd5239  alpine.tar.gz" | sha256sum -c -
dist/native/vmia import alpine.tar.gz                     # unpacks into ~/.vmia (VMIA_HOME)

dist/native/vmia shell cat /etc/alpine-release            # 3.21.3
dist/native/vmia shell -- sh -c 'uname -a; ls / | wc -l'  # Linux vmia 6.6.0 ... / 17
dist/native/vmia                                          # an interactive Alpine login shell
```

Without `import`, `vmia shell` downloads the same image and verifies it on first use.

### Snapshot and resume

```sh
root=${VMIA_HOME:-$HOME/.vmia}/images/default/rootfs
dist/native/vmia run --name counter --root "$root" /bin/sh -c \
  'i=0; while :; do i=$((i+1)); [ $((i % 100000)) = 0 ] && echo tick $i; done' &
sleep 3                                                   # let it print a few ticks
dist/native/vmia snapshot --exit counter counter.snap     # saves it; the source exits
wait
dist/native/vmia restore --root "$root" counter.snap      # counts on from the next tick; ^C to stop
```

The restored process prints the tick after the last one the source printed. `snapshot` without
`--exit` leaves the process running. If VMIA cannot take a snapshot, `vmia snapshot` says why
(`no snapshot: ...`) and exits 1. The process keeps running.

### Move it into WebAssembly

```sh
python3 runtime/tools/pack_rootfs.py alpine.tar.gz alpine.pack
sh runtime/tools/build_wasm.sh dist/wasm                  # needs Zig; Node.js 22+ to run
dist/native/vmia run --name counter --root alpine.pack /bin/sh -c \
  'i=0; while :; do i=$((i+1)); [ $((i % 100000)) = 0 ] && echo tick $i; done' &
sleep 3
dist/native/vmia snapshot --exit counter counter.snap
wait
node runtime/embed/js/node.mjs --wasm dist/wasm/vmia.wasm --image alpine=alpine.pack \
  --snapshot counter.snap restore --lazy --root alpine mem://snap
```

No `--cpu` is needed: the native default baseline (`x86-64-v3-crypto` on most machines: AVX2, FMA,
AES-NI) is one the WebAssembly runtime executes in full. Programs it starts itself see `x86-64-v2`,
whose SSE code it runs faster. The same snapshot also opens in a browser
page (`?restore=URL`, see the [cookbook](docs/cookbook.md#4-browser-webassembly--single-file-html5-oci2html)).

## Where it runs

From the [capability matrix](tests/matrix/CAPABILITY_MATRIX.md). "Compiled only" means that the build
succeeds but nobody has run it on that host yet.

| Host | Linux guest | Status |
| --- | --- | --- |
| Linux x86-64 | x86-64 | Runs; the reference host. Release-checked: run, snapshot, restore. Restores the browser page's sessions (check H) |
| Linux ARM64 | AArch64 | Runs (tested in QEMU) |
| Windows x64 | x86-64 | Runs. Every push to `main` runs the guest smoke test ([`tests/linux/smoke.c`](tests/linux/smoke.c), about 360 checks) and migration to and from Linux and WebAssembly on a real Windows machine, as a service without the default AppContainer sandbox. Restoring a session saved by the browser page has not been run on Windows yet |
| macOS, Apple Silicon | AArch64; x86-64 through Rosetta | The release's `vmia` is one universal executable: its arm64 part runs AArch64 guests and starts its own x86-64 part, under Rosetta, for an x86-64 program or snapshot. Cross-built on Linux and tested on GitHub's hosted Apple Silicon runners (macOS 15 and 26, VMs), not on a user's own Mac; macOS 15 or later. On `macos-15`, AArch64 guests and the restores of snapshots taken by the browser page and by Linux's default CPU (`x86-64-v3-crypto`) have passed; some steps are still being fixed. Rosetta executes AVX, AVX2, FMA, BMI1/2, AES-NI and PCLMULQDQ but its CPUID reports none of the x86-64-v3 bits, and on macOS 15 it runs no XSAVE family: the x86-64 part records what Rosetta runs and emulates the guest's XSAVE family itself. Development builds (Xcode) run the development suites on an M1 Max, with the `shadow` and Apple Hypervisor (`hv`) engines |
| macOS, Intel | x86-64 | The same universal `vmia`, its x86-64 part run natively. Run by CI on GitHub's hosted Intel runners (`macos-15-intel`, `macos-26-intel`, VMs), where it is still being fixed; macOS 15 or later; no result from a physical Intel Mac |
| Windows ARM64 | AArch64 | Compiled only |
| WebAssembly: Node.js, Chromium | x86-64, AArch64 | Runs; one `vmia.wasm` for both ISAs. Networking only through a Wisp relay (TCP and DNS, no raw UDP) |
| iOS (in an app) | AArch64 | iOS Simulator only; physical devices are compiled only |

See the [guide](docs/guide.md#platform-support) and [RELEASE_SUPPORT.md](RELEASE_SUPPORT.md) for
what each release checks.

## Performance

On Linux x86-64, compute-bound code takes 1.1 to 2.0 times as long as native code, and SQLite,
Python and `git` workloads 2.2 to 2.8 times as long; compiling a C project takes 4.6 times as
long. Process creation is the slowest operation: `fork` takes about 10 times as long as native,
and `fork`+`exec` about 20 times as long, which slows shell-heavy workloads. These are the
`vmia-shadow` medians of one interleaved run (10 repetitions) on a shared 4-CPU x86-64 VM, from a
build with uncommitted changes, with most results marked noisy:
[`tests/perf/results/f457797-linux-x86_64.md`](tests/perf/results/f457797-linux-x86_64.md) says
which to trust. WebAssembly runs are slower again. See [docs/benchmarks.md](docs/benchmarks.md).

A smaller set of the same benchmarks runs every night on several machines (GitHub's x86-64 and
ARM64 runners, vmia.wasm in Node, the project's AMD EPYC runner), each as vmia/native on the same
machine; the [live matrix](https://github.com/beordle/vmia/blob/perf-data/BENCHMARKS.md) keeps the
last 10 rounds of each:

![vmia/native, median of the last rounds](https://raw.githubusercontent.com/beordle/vmia/perf-data/summary.svg)

## More

- [Guide](docs/guide.md): the Blender render, the checkpoint demo, the coding agent, the JavaScript SDK
  ([`@vmia/runtime`](https://www.npmjs.com/package/@vmia/runtime)) and tracing
- [Cookbook](docs/cookbook.md): builds for every host, mounts, egress, the browser page, lazy restore over HTTP, GDB/LLDB
- [Comparison](docs/comparison.md) with WebVM, v86, container2wasm, Blink, QEMU user mode, gVisor, CRIU and others
- [AGENTS.md](AGENTS.md), [CONTRIBUTING.md](CONTRIBUTING.md) and the [developer guide](runtime/README.md); design notes
  (mostly in Chinese) are in [runtime/refactor/](runtime/refactor/ARCHITECTURE.md)

## License

[MIT](LICENSE). See the [third-party notices](THIRD_PARTY_NOTICES.md) for bundled code.
[Report vulnerabilities privately](SECURITY.md#reporting-a-vulnerability).
