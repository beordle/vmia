# Security Policy

## Security Model and Trust Boundaries

Run only **trusted programs, root filesystems, and snapshots** directly with the native VMIA CLI. If a workload is untrusted, use a separately configured OS sandbox or VM that confines the entire VMIA deployment, including its launcher, workers, and brokers.

| Deployment Mode | Isolation Boundary | Intended Use |
| --- | --- | --- |
| **Native CLI (`vmia` on Linux, macOS, or Windows)** | Treat the guest and the native runtime as part of the invoking account's trust domain. Worker restrictions vary by host, engine, and configuration. Apple `hv` is an execution engine and follows this same trust model. | Trusted Linux CLI tools, build toolchains, and development workloads. |
| **WebAssembly in a browser (`vmia.wasm` / `vmia-mt.wasm`)** | The browser provides Wasm memory isolation and enforces origin permissions. The embedding page controls the host APIs, files, and network capabilities exposed to the runtime, including access to a Wisp relay. | Browser playgrounds. To accept untrusted workloads, use a dedicated origin and expose only the capabilities the workload needs. |
| **WebAssembly in Node or another native embedder** | The embedding process defines the host capabilities available to the runtime through its imports and services. Treat the host process as part of the deployment's trust domain. | Trusted workloads or an embedder confined by a separate OS sandbox or VM. |
| **Wisp relay (`runtime/embed/wisp/`)** | A separate service that makes outbound connections under its own account and destination policy. Use token authentication, a browser origin allowlist, and stream limits. Keep private destinations blocked in public deployments. | Proxying outbound connections for browser guests. Set `WISP_TOKEN` and `ALLOWED_ORIGINS` on the Cloudflare relay, or `--token` and `--origin` on the Node relay. |

### Native CLI controls

- `--root DIR:ro` makes the guest's root mount read-only. With `--upper DIR`, guest writes to that root go into a host-backed upper layer. Each `-v` exposes a separate host path to the guest. Use `:ro` on a bind mount when it needs only read access.
- `--egress deny` or a proxy URL controls guest networking handled by VMIA. `--dns` configures guest DNS separately. Host-side operations such as `vmia pull` use the host's network settings.
- Worker sandboxing and the options above limit specific operations. The deployment's external OS policy is responsible for confinement of untrusted workloads. Keep credentials and sensitive files, environment variables, and sockets outside the environment exposed to the workload.

### Snapshot inputs and storage

Never commit captured snapshots or upload them as test artifacts. Use synthetic headers for format rejection tests. A snapshot can contain guest memory, including credentials and other sensitive data. Restrict access to snapshots as you would to the running workload's data. Restore snapshots from trusted producers together with the expected root filesystem and mounts. Apply the same trust requirement to snapshots fetched over HTTP.

### Out-of-Scope Threat Claims
- Native guest-to-host isolation when the complete VMIA deployment runs without external confinement.
- Timing side channels inside WebAssembly linear memory.

## Reporting a Vulnerability

If you discover a security vulnerability (for example: Wisp relay SSRF/origin-bypass, archive path-traversal during `vmia import` tar extraction, snapshot parser memory corruption, or memory safety issues in `core/`), please report it privately via GitHub Security Advisories rather than opening a public issue.
