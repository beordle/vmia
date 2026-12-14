<h1 align="center">VMIA</h1>

<p align="center"><b>Save a running Linux process in your browser. Load it on your laptop.</b><br>
No VM. No root. No code changes.</p>

<p align="center">
  <a href="https://play.wisp.me"><b>▶ Try it in your browser</b></a> ·
  <a href="#install">Install</a> ·
  <a href="docs/guide.md">Guide</a> ·
  <a href="README.zh-CN.md">中文</a>
</p>

<!-- HERO (30 s): a Python session in the browser -> Save -> `vmia restore` in a Mac terminal ->
     the variables are still there -> back to the browser. Shot list: docs/launch/demo-script.md. -->

## Save here, load there

1. Open [play.wisp.me](https://play.wisp.me). A real Alpine Linux shell starts in about a second.
2. Run something, then click **Save**. You get `session.vmia-snap`.
3. On your own machine:

   ```sh
   curl -fsSL https://play.wisp.me/install.sh | sh
   vmia restore session.vmia-snap        # it continues where it stopped
   ```

The same file loads on Linux, macOS and Windows, or back in the browser.

## Install

| Where | Command |
| --- | --- |
| Linux, macOS | `curl -fsSL https://play.wisp.me/install.sh \| sh` |
| Windows (PowerShell) | `irm https://play.wisp.me/install.ps1 \| iex` |
| JavaScript: Node.js, browsers | `npm install @vmia/runtime` |

The installers download a release archive from GitHub Releases, check its SHA-256 and install
`vmia` into your user directory, without administrator rights. To build from source, see
[Build from source](#build-from-source).

## Why it is different

- **Any program, unmodified.** The whole process is saved: memory, threads, open files, pipes,
  the terminal. It resumes at the instruction where it stopped.
- **No kernel to boot.** A guest program starts in about 0.2 s in WebAssembly under Node.js
  ([benchmarks](docs/benchmarks.md)), and the browser page shows a shell prompt in about a second.
  The page needs no COOP/COEP headers, so any static host can serve it, and one `vmia.wasm` runs
  both x86-64 and ARM64 programs.
- **Moves between operating systems.** Every push to `main` carries a running process between
  Linux x86-64, native Windows x64 and WebAssembly, in all six directions, and checks that it
  continues without losing or repeating a step ([`tests/migrate/across.py`](tests/migrate/across.py)).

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

VMIA runs unmodified Linux ELF programs as ordinary user processes on Linux, macOS, Windows
and WebAssembly (Node.js, browsers). It translates the guest's machine code and implements
Linux system calls itself, in user space. It does not boot a kernel, and it does not need a
container runtime or administrator rights. All hosts share the implementation of processes,
files, sockets and snapshots. As a result, a snapshot taken on one host can be restored on another.

**Use case: programs that wait.** An AI agent proposes a patch and asks for approval. VMIA saves
the agent process to a file, so the machine can be released; after approval, the agent resumes
with the patch still in memory, wherever you load it. The
[coding-agent example](examples/coding-agent/README.md) runs offline without a model API key.

<p align="center">
  <a href="docs/blender/README.md"><img src="docs/blender/stack.gif" width="384" height="256" alt="Three rounded tiles separate, twist and stack again beneath a white V. Linux Blender rendered the animation in VMIA on Apple Silicon."></a>
</p>

Linux Blender 4.3 rendered this animation on the CPU inside VMIA on Apple Silicon. A test frame
gave [identical pixels](docs/blender/README.md#compare-the-renders) on Linux x86-64, macOS Rosetta
and Node.js WebAssembly.

## Build from source

On Linux x86-64:

Install [Zig 0.15.2](https://ziglang.org/download/) (`pip install ziglang==0.15.2` works) and
put it on `PATH`, or set `ZIG=/path/to/zig`. Then run these commands from a clone of this repository:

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

The build took about 45 seconds on a 4-core x86-64 machine. Without `import`, `vmia shell` downloads
the same image and verifies it on first use.

### Snapshot and resume, in three commands

```sh
root=${VMIA_HOME:-$HOME/.vmia}/images/default/rootfs
dist/native/vmia run --name counter --root "$root" /bin/sh -c \
  'i=0; while :; do i=$((i+1)); [ $((i % 100000)) = 0 ] && echo tick $i; done' &
dist/native/vmia snapshot --exit counter counter.snap     # after a few ticks
dist/native/vmia restore --root "$root" counter.snap      # counts on from the next tick; ^C to stop
```

In our run, the source stopped at `tick 800000` and the restored process printed `tick 900000`
next. `snapshot` without `--exit` leaves the process running. If VMIA cannot take a snapshot,
`vmia snapshot` says why (`no snapshot: ...`) and exits 1. The process keeps running.

### Move it into WebAssembly

```sh
python3 runtime/tools/pack_rootfs.py alpine.tar.gz alpine.pack
sh runtime/tools/build_wasm.sh dist/wasm                  # needs Zig; Node.js 22+ to run
dist/native/vmia run --name counter --cpu x86-64-v2 --root alpine.pack /bin/sh -c \
  'i=0; while :; do i=$((i+1)); [ $((i % 100000)) = 0 ] && echo tick $i; done' &
dist/native/vmia snapshot --exit counter counter.snap
node runtime/embed/js/node.mjs --wasm dist/wasm/vmia.wasm --image alpine=alpine.pack \
  --snapshot counter.snap restore --lazy --root alpine mem://snap
```

`--cpu x86-64-v2` limits the guest to CPU features that the WebAssembly runtime also offers.
Without it, the restore stops and names the missing feature (`pclmulqdq`). The same snapshot also opens in a browser
page (`?restore=URL`, see the [cookbook](docs/cookbook.md#4-browser-webassembly--single-file-html5-oci2html)).

## Where it runs

From the [capability matrix](tests/matrix/CAPABILITY_MATRIX.md). "Compiled only" means that the build
succeeds but nobody has run it on that host yet.

| Host | Linux guest | Status |
| --- | --- | --- |
| Linux x86-64 | x86-64 | Runs; the reference host. Release-checked: run, snapshot, restore |
| Linux ARM64 | AArch64 | Runs (tested in QEMU) |
| macOS, Apple Silicon | AArch64; x86-64 through Rosetta | Runs. Release-checked: AArch64 run, snapshot, restore. Engines: `shadow` and Apple Hypervisor (`hv`) |
| Windows x64 | x86-64 | Runs. Every push to `main` runs the guest smoke test (about 300 checks) and migration on a native Windows machine |
| Windows ARM64 | AArch64 | Compiled only |
| WebAssembly: Node.js, Chromium | x86-64, AArch64 | Runs; one `vmia.wasm` for both ISAs. Networking only through a Wisp relay (TCP and DNS, no raw UDP) |
| iOS (in an app) | AArch64 | iOS Simulator only; physical devices are compiled only |

See the [guide](docs/guide.md#platform-support) and [RELEASE_SUPPORT.md](RELEASE_SUPPORT.md) for
what each release checks.

## Performance

On Linux x86-64, compute-bound code takes 1.1 to 1.7 times as long as native code. SQLite, Python and
`git` workloads take 2.2 to 2.8 times as long, and compiling a C project 4.6 times as long.
Process creation is the slowest operation: `fork` takes about 10 times as long as native, and
`fork`+`exec` about 20 times as long, which slows shell-heavy workloads.
WebAssembly runs are slower again. See [docs/benchmarks.md](docs/benchmarks.md) for methods,
machines and raw reports.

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
