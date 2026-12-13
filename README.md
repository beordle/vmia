# VMIA

VMIA runs supported Linux ELF programs in user space without root or a container runtime. It can save a running workload to a local checkpoint and resume it later.

**Get VMIA Alpha** from the [download index](https://wisp.me/downloads/) or [GitHub Releases](https://github.com/beordle/vmia/releases). Extract the archive for your host and follow the Quick Start inside it.

**Release-tested** on Linux x86-64 and Apple Silicon macOS with matching Linux guests, using Shadow for ELF execution, checkpoint and restore. Linux AArch64, macOS Rosetta, Windows x64 and ARM64, and WebAssembly archives are previews. See [Alpha release support](RELEASE_SUPPORT.md) for what each archive is checked for.

Use the native CLI for trusted programs, root filesystems, and snapshots. Run untrusted workloads inside a separately configured OS sandbox or VM. See the [security model](SECURITY.md).

```text
                Unmodified Linux ELF + RootFS (Alpine / Debian / ...)
                                         │
                   ┌─────────────────────▼─────────────────────┐
                   │     VMIA Core (core/) + Unified GuestAbi  │
                   │  Syscalls, M:N Sched, Signals, VFS/FUSE,  │
                   │  epoll, PTY, GPU/Audio, Portable Snapshots│
                   └─────────────────────┬─────────────────────┘
                                         │
      ┌──────────────────┬───────────────┴──────────────┬──────────────────┐
      ▼                  ▼                              ▼                  ▼
Linux / macOS / iOS  Windows x64/ARM64          WebAssembly           ESP32-S3
Shadow JIT /         Shadow JIT                 Online JIT + IR       IR Interp + Flash XIP
Apple HV (M:N)       (VEH lazy pager)           MT (SAB) / no-COOP    (8 MiB PSRAM + lwIP)
```

---

## Why VMIA?

| | Capability | What it unlocks |
| --- | --- | --- |
| **Zero-Privilege Linux** | User-mode execution without Docker or root | `vmia shell` for trusted CLI tools, development, and CI |
| **Hybrid Shadow Engine** | Shadow JIT + Apple `hv` + Wasm Online JIT + No-JIT | Best execution tier per host with one shared Linux kernel ([deep dive](docs/hybrid-shadow-engine.md)) |
| **Cross-OS Live Handoff** | Checkpoint & HTTP `206 Range` lazy restore | Resume supported workloads across compatible VMIA hosts |
| **Browser & Mobile Wasm** | `vmia-mt.wasm` (multi-core) + `vmia.wasm` (no-COOP) | Full Alpine / Python / SQLite in a static page or offline single-file HTML5 |
| **Guest Filesystem & Egress Controls** | `--root DIR:ro`, `--upper DIR`, `--egress` | Use a read-only base image, direct root writes to an upper layer, and configure guest networking |
| **GUI, GPU, Audio & GDB** | Wayland, OpenGL ES 3.0, `/dev/dsp`, GDB/LLDB RSP | Run Linux desktop/3D apps and debug ELFs from host LLDB/GDB without disabling SIP |

---

## Quick Start

### 1. Get a native CLI

**Windows x64 preview** — Extract `vmia-windows-x86_64.zip` from the [downloads](https://wisp.me/downloads/) and double-click `vmia.exe`. The first launch downloads and verifies Alpine. In the Linux shell, run `echo hello > /root/note` and then `exit`. Open PowerShell in the extracted folder to read it back and reopen the shell.

```powershell
.\vmia.exe shell -- cat /root/note
.\vmia.exe shell
```

Your home and installed packages persist under `%LOCALAPPDATA%\VMIA`. See the [Windows guide](docs/cookbook.md#windows-x64-with-the-default-appcontainer) for terminal shortcuts and sharing a project folder.

On Linux x86-64 or Apple Silicon macOS, extract the matching [Alpha archive](https://wisp.me/downloads/) and change into the directory containing `vmia`. Keep the macOS worker bundle beside the executable.

To build from a repository checkout on Apple Silicon, install the Xcode Command Line Tools and run this block from the checkout.

```sh
sh runtime/tools/build_macos.sh /tmp/vmia && export VMIA_BIN=/tmp/vmia/vmia
```

On Linux x86-64, put Zig 0.15.2 on `PATH` and run the Linux build from the checkout.

```sh
sh runtime/tools/build_linux.sh /tmp/vmia && export VMIA_BIN=/tmp/vmia/vmia
```

Run `"${VMIA_BIN:-./vmia}" shell` for an interactive Alpine shell.

### 2. Checkpoint and resume a live counter

Copy the block into a POSIX shell. It uses the Shadow engine and a fresh state directory. `vmia pull default` downloads, verifies, and unpacks the matching Alpine 3.21.3 image over HTTPS. With a trusted local Alpine minirootfs for the matching guest architecture, replace that line with `"$vmia" import /path/to/alpine-minirootfs.tar.gz`.

```sh
(
    set -eu
    vmia=${VMIA_BIN:-./vmia}
    demo=$(mktemp -d /tmp/vmia-demo.XXXXXX)
    export VMIA_HOME="$demo/state"
    trap '"$vmia" stop counter >/dev/null 2>&1 || :; rm -rf "$demo"' EXIT
    trap 'exit 1' HUP INT TERM

    "$vmia" pull default
    root="$VMIA_HOME/images/default/rootfs"
    "$vmia" run --name counter --engine shadow --root "$root:ro" \
        /bin/busybox sh -c '
            i=1
            while [ "$i" -le 3 ]; do
                printf "tick %s\n" "$i"
                if [ "$i" -eq 1 ]; then
                    while [ ! -f /resume-counter ]; do :; done
                fi
                i=$((i + 1))
            done
        ' >"$demo/before" &
    source_pid=$!

    tries=0
    until grep -qx 'tick 1' "$demo/before"; do
        if [ "$tries" -ge 15 ] || ! kill -0 "$source_pid" 2>/dev/null; then
            echo 'Counter did not reach tick 1' >&2
            exit 1
        fi
        tries=$((tries + 1))
        sleep 1
    done

    "$vmia" snapshot --exit counter "$demo/counter.snap"
    wait "$source_pid"
    test -s "$demo/counter.snap"

    touch "$root/resume-counter"
    "$vmia" restore --name counter --engine shadow --root "$root:ro" \
        "$demo/counter.snap" >"$demo/after"

    printf 'tick 1\n' | diff - "$demo/before"
    printf 'tick 2\ntick 3\n' | diff - "$demo/after"
    printf 'Before checkpoint:\n'
    cat "$demo/before"
    printf 'After restore:\n'
    cat "$demo/after"
)
```

The guest pauses after `tick 1`. `snapshot --exit` saves the running instance and stops it before the host creates the marker file. Restore reattaches the same root filesystem and resumes the shell with its in-memory counter. The two `diff` commands check the output below. The demo removes its temporary files when it exits.

```text
Before checkpoint:
tick 1
After restore:
tick 2
tick 3
```

### 3. Turn any Docker / OCI image into a single offline HTML5 file (`oci2html`)
```sh
python3 runtime/tools/oci2html.py alpine:3.21 -o alpine.html   # double-click file:// in Chrome/Safari
```
Or serve a multi-core browser page (`vmia-mt.wasm` + zero-COOP fallback):
```sh
ZIG=.../zig sh runtime/tools/build_web.sh /path/to/rootfs /tmp/web
node runtime/embed/web/serve.mjs /tmp/web
```

See the [Cookbook](docs/cookbook.md) for macOS `--engine hv`, guest mount and egress controls, remote snapshots, GDB/LLDB, and ESP32-S3 QEMU recipes.

---

## VMIA kernel tracing

On macOS and Linux, record an instance from startup and inspect it from a second terminal.
Use a new absolute path for each recording. The example assumes an unpacked guest root with BusyBox.

```sh
vmia=${VMIA_BIN:-./vmia}
log=$(mktemp -d /tmp/vmia-trace.XXXXXX)/run.vmtrace
echo "$log"
"$vmia" run --record "$log" --root "$ROOT" /bin/busybox sleep 60
```

In the second terminal set `log` to the printed path.

```sh
vmia=${VMIA_BIN:-./vmia}
"$vmia" trace waits "$log"
"$vmia" trace timeline "$log" --kind resource.limit --json
"$vmia" trace export "$log" > run.perfetto.json
```

The reader works directly on the recording, even when the guest has stopped responding.
From a checkout, run `python3 runtime/tools/trace_report.py "$vmia" "$log" > report.json`
for latency percentiles, slowest events, resource limits and current waits.
See [kernel tracing](runtime/refactor/tracing.md) for wait chains, capacity failures,
event loss, guest-specific probes and full syscall recording.

## Platform Support

The Alpha release acceptance check exercises Linux x86-64 and Apple Silicon macOS with their matching Linux guests. See [release support and preview artifacts](RELEASE_SUPPORT.md).

| Host | Guest | Status |
| --- | --- | --- |
| **Linux x86-64 / AArch64** | x86-64 / AArch64 | Reference worker: Shadow JIT, snapshots, `userfaultfd` lazy restore, FUSE, GPU/ALSA, GDB RSP |
| **macOS (Apple Silicon)** | AArch64 (`shadow` & `--engine hv`), x86-64 (Rosetta) | App Sandbox broker, Apple `hv` M:N engine, `hv ↔ shadow` & cross-OS migration, CGL/Metal, CoreAudio, Wayland, 64-bit Wine |
| **WebAssembly (Browser / Node)** | x86-64 + AArch64 (unified single `vmia.wasm`) | Auto-detects ELF `e_machine` (`x86-64` & `AArch64`) in one `vmia.wasm` / `vmia-mt.wasm`, online Wasm JIT, V8 tail calls / WebKit 10-deep fallback, WebGPU/Vulkan/WebAudio/Wayland, Wisp relay, WebRTC P2P migration |
| **iOS (Simulator / App)** | AArch64 | `VMIA.xcframework`, no-JIT threaded execution, EAGL GPU, CoreAudio, PTY *(Simulator verified; device ongoing)* |
| **ESP32-S3 (8 MiB PSRAM)** | x86-64 | Flash XIP `ELFROOT3`, lwIP sockets, COS lazy restore *(QEMU 9.2.2 verified; physical board pending)* |
| **Windows x64 / ARM64** | x86-64 / AArch64 | [Windows x64 AppContainer](docs/cookbook.md#windows-x64-with-the-default-appcontainer) and Shadow tested on Windows Server 2025. ARM64 cross-compiled only |

Per-feature status across all 10 `Host × ISA` targets: **[Capability Matrix](tests/matrix/CAPABILITY_MATRIX.md)** · **[Platform Baseline](tests/elf-runtime/BASELINE.md)**.

---

## Development & CI

Local development and GitHub Actions share one task graph via [moon](https://moonrepo.dev/) (`moon.yml`):

```sh
sh tests/release/check_host.sh       # Native archive acceptance and full core suite on Linux
moon run vmia:check-quick            # layout + core/gles ASan unit tests + JS syntax + guest GLES
moon run vmia:build-all              # parallel cross-compile of all host targets
moon run vmia:live-wasm-mixed-node   # dual-arch Wasm E2E (Python 3.12, SQLite, Zstd, CPU/crypto)
moon run vmia:live-macos             # macOS Apple Silicon suite (shadow + hv + Rosetta + GPU/Audio/GUI/GDB)
```

The [self-hosted runners](CONTRIBUTING.md#self-hosted-runners) run preflight on pushes to `main` and manual dispatches. Linux builds a Windows x64 executable and Linux guest programs for the native Windows smoke test. Manual preflight also installs Python, Git and Node.js in Alpine and runs them against a [shared Windows project](docs/cookbook.md#work-with-a-windows-project).

Version-tag releases run the full Linux core suite and the Linux x86-64 and Apple Silicon macOS release baselines on the tagged commit. Uploads to wisp.me require those checks and verification of the packaged release archives. A manual run of the release workflow builds and verifies the bundle in GitHub Actions.

Conformance & stress testing includes external Linux suites under [tests/external/](tests/external/) (gVisor syscall tests and LTP), Go runtime preemption/stress (`moon run vmia:ci-go`), LeakSanitizer CI, and dual-arch QEMU + Wasm E2E suites.

---

## Deep Dives & Documentation

- **[Hybrid Shadow Engine](docs/hybrid-shadow-engine.md)** — Shadow JIT, Apple HV, WebAssembly online JIT, and no-JIT tiers
- **[Benchmarks & Methodology](docs/benchmarks.md)** — Full Linux, macOS, and WebAssembly TabBench / mixed-workload results
- **[Cookbook & Recipes](docs/cookbook.md)** — Cross-host builds, `--engine hv`, lazy COS snapshots, guest mount and egress controls, GDB/LLDB, ESP32-S3
- **[CONTRIBUTING.md](CONTRIBUTING.md)** · **[AGENTS.md](AGENTS.md)** — Prerequisites, layer boundaries, and contributor rules
- **[Runtime Developer Guide](runtime/README.md)** · **[Design Docs](runtime/refactor/ARCHITECTURE.md)** *(design notes under `runtime/refactor/` are primarily in Chinese)*
- **[Known Defects](runtime/refactor/90-known-defects.md)** · **[Open TODOs](runtime/refactor/TODO.md)**

---

## Security & License

See [SECURITY.md](SECURITY.md) for the trust model and vulnerability reporting.
VMIA is licensed under the [MIT License](LICENSE). Third-party vendored libraries and external test suites are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
