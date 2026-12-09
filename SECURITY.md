# Security Policy

## Reporting a Vulnerability

Please report suspected security vulnerabilities privately via **GitHub Security Advisories**
(`Security` → `Advisories` → `Report a vulnerability` on this repository). Do not open public
GitHub issues for undisclosed vulnerabilities.

When reporting, please include:
- The host OS, architecture, and execution mode (`--engine`, `--sandbox`, or WebAssembly).
- A minimal reproduction (command line, guest binary/script, or malformed snapshot/protocol input).
- The specific security boundary you believe was violated (see below).

---

## Threat Model & Security Boundaries

VMIA is a user-mode Linux kernel and binary translation runtime that runs unmodified Linux ELF
programs across multiple hosts. **Whether a given execution mode constitutes a security boundary
depends on the host and sandbox configuration:**

| Host / Mode | Security Boundary? | Isolation Mechanism |
| --- | --- | --- |
| **macOS (`shadow`, default `--sandbox app-sandbox`)** | **Yes** | Signed Apple App Sandbox worker (`ELFRuntimeWorker.app`) + trusted rootfs/egress broker |
| **Windows (default `--sandbox appcontainer`)** | **Yes** | Windows AppContainer worker + trusted rootfs/egress broker |
| **WebAssembly (`vmia.wasm` / `vmia-mt.wasm`)** | **Yes (browser/Wasm)** | Browser / WebAssembly linear-memory sandbox; Wisp relay origin/ACL policy |
| **Linux (`x86-64` / `aarch64`)** | **No** | Runs as an ordinary process with the invoking user's permissions |
| **macOS `--engine hv` (Apple Hypervisor.framework)** | **No (host-side)** | Guest code runs in EL0/EL1 VM, but the worker process runs **unsandboxed** (required by `com.apple.security.hypervisor`) |
| **Any host with `--sandbox none`** | **No** | Host sandboxing is explicitly disabled |
| **iOS / ESP32-S3** | **Host-defined** | Bounded by the embedding iOS app sandbox or MCU firmware environment |

### In Scope

The following issues **are** considered security vulnerabilities:
- **Sandbox / broker escapes** on macOS (`--sandbox app-sandbox`) or Windows (`--sandbox appcontainer`):
  - Reading, writing, or creating host files outside the directories explicitly mounted via `--root`, `--upper`, or `-v`, including symlink traversal (`..`, absolute symlinks, TOCTOU) across the rootfs broker.
  - Bypassing `--egress deny`, `--egress socks5://...`, `--egress http://...`, or `--dns` rules from inside a sandboxed worker.
  - Memory corruption in the **trusted broker / supervisor process** triggered by a malicious sandboxed worker over the IPC channel.
- **Wisp relay policy bypasses** (`runtime/embed/wisp/`): bypassing `ALLOWED_ORIGINS`, authentication tokens, or IP/host allowlists/denylists.
- **Archive extraction traversal** (`vmia import`, `core/util/archive.h`): writing outside the target rootfs directory via crafted tar archives (Zip Slip / symlink escape).
- **TLS verification bypasses** (`core/fetch/`): certificate validation or hostname verification failures when fetching images or remote snapshots over HTTPS.

### Out of Scope

The following are **not** considered security vulnerabilities:
- **Guest-to-host escapes on Linux**, under `--sandbox none`, or under macOS `--engine hv`: these modes are explicitly documented as **not** a host security boundary and are intended for trusted workloads or to be wrapped in an outer OS/container sandbox.
- **Guest-internal crashes or DoS**: a malicious guest crashing itself, exhausting its own memory/CPU, or triggering an assertion inside an unsandboxed worker.
- **Untrusted snapshots**: `vmia restore` restores arbitrary guest registers and memory state; snapshot files are currently treated as trusted inputs (only broker/supervisor memory safety during restore setup is in scope).
- **Side-channel attacks** (Spectre, Meltdown, timing/cache side channels) across guest/host or between translated blocks.
- **Issues in vendored third-party libraries** (`runtime/third_party/`) that are not reachable through VMIA's exposed attack surface (please report upstream first, or include a VMIA-reachable PoC).
