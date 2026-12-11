# Security Policy

## Security Model and Trust Boundaries

VMIA is a **user-mode Linux ELF runtime**, not a hardware virtualization hypervisor or OS-level isolation kernel. Understanding its trust boundary per host is essential:

| Deployment Mode | Isolation Boundary | Intended Use |
| --- | --- | --- |
| **Native CLI (`vmia` on Linux / macOS / Windows)** | **Not a security boundary.** Guest programs execute in user space with the invoking user's OS permissions (on macOS, optional App Sandbox broker constrains filesystem access). | Running trusted Linux CLI tools, build toolchains, and development workloads without Docker or root. |
| **WebAssembly (`vmia.wasm` / `vmia-aarch64.wasm` in Browser)** | **Browser WebAssembly & Web Worker sandbox.** Guest memory lives inside Wasm linear memory, files live in an in-memory/packed rootfs, and outbound network access requires an explicit Wisp relay (`--egress wss://...`) controlled by the embedder. | Running untrusted or semi-trusted Linux programs, interactive playgrounds, and client-side sandboxes inside a browser tab. |
| **Wisp Relay (`runtime/embed/wisp/`)** | Origin allowlist (`ALLOWED_ORIGINS`), optional bearer token (`WISP_TOKEN`), stream concurrency limits (`MAX_STREAMS`), and private-IP/SSRF blocking (`admit.mjs`). | Proxying outbound TCP/DNS from browser Wasm guests. Always configure `ALLOWED_ORIGINS` and `WISP_TOKEN` in production. |

### Out-of-Scope Threat Claims
- Guest-to-host privilege escalation on the native Linux/Windows/macOS CLI when running untrusted binaries without an external OS sandbox (e.g., seccomp, App Sandbox, container, or VM).
- Timing side channels inside WebAssembly linear memory.

## Reporting a Vulnerability

If you discover a security vulnerability (for example: Wisp relay SSRF/origin-bypass, archive path-traversal during `vmia import` tar extraction, snapshot parser memory corruption, or memory safety issues in `core/`), please report it privately via GitHub Security Advisories rather than opening a public issue.
