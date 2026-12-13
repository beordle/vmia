# Third-Party Notices

VMIA itself is licensed under the [MIT License](LICENSE).

This repository vendors two distinct categories of third-party software:

1. **Runtime vendored libraries (`runtime/third_party/`)** — compiled into or bundled with VMIA binaries/pages. Every runtime library is under a permissive license compatible with MIT (Apache-2.0, BSD-3-Clause, or MIT).
2. **External conformance test suites (`tests/external/`)** — unmodified upstream Linux test suites compiled only as guest ELF test binaries during testing. They are **never** linked into or distributed with VMIA runtime binaries.

Each component has an `UPSTREAM.txt` in the source checkout with its version, source and SHA-256 digests for the tree or individual files.

---

## 1. Runtime Vendored Libraries (`runtime/third_party/`)

| Component | Version | License (Selected) | Repository | License File |
| --- | --- | --- | --- | --- |
| **Mbed TLS** | 3.6.8 (`v3.6.8`) | Apache-2.0 *(dual Apache-2.0 / GPL-2.0-or-later; VMIA selects Apache-2.0)* | https://github.com/Mbed-TLS/mbedtls | [LICENSE](runtime/third_party/mbedtls/LICENSE) |
| **Zstandard (decoder)** | 1.5.7 | BSD-3-Clause *(dual BSD-3-Clause / GPL-2.0; VMIA selects BSD-3-Clause)* | https://github.com/facebook/zstd | [LICENSE](runtime/third_party/zstd/LICENSE) |
| **Berkeley SoftFloat** | 3e | BSD-3-Clause | https://github.com/ucb-bar/berkeley-softfloat-3/tree/f74b1e48110ac3a27dd49b787d164e55e42d81d1 | [COPYING.txt](runtime/third_party/softfloat3/COPYING.txt) |
| **virglrenderer** | 1.1.0 | MIT *(plus Khronos `gl.xml` registry, Apache-2.0)* | https://gitlab.freedesktop.org/virgl/virglrenderer | [COPYING](runtime/third_party/virglrenderer/COPYING) |
| **xterm.js** | `@xterm/xterm` 6.0.0, `@xterm/addon-fit` 0.11.0 | MIT | https://github.com/xtermjs/xterm.js | [LICENSE](runtime/third_party/xterm/LICENSE), [LICENSE-addon-fit](runtime/third_party/xterm/LICENSE-addon-fit) |

---

The generated OpenGL declarations use `gl.xml`, copyright 2013–2026 The Khronos Group Inc., under Apache-2.0. The Apache 2.0 text is included in the Mbed TLS license file listed above.

Binary release archives include the runtime license files listed above. The test-suite license links below refer to the source checkout.

## 2. External Conformance Test Suites (`tests/external/`)

These components are used solely as external test harnesses and test dependencies to measure Linux syscall conformance (`tests/external/README.md`). They are not part of VMIA's runtime distribution.

| Component | Version | License | Repository | License File |
| --- | --- | --- | --- | --- |
| **gVisor syscall tests** | `release-20261130.0` | Apache-2.0 | https://github.com/google/gvisor | [LICENSE](tests/external/gvisor/upstream/LICENSE) |
| **Linux Test Project (LTP)** | `20260930` | **GPL-2.0-or-later** *(test suite only; never linked into VMIA)* | https://github.com/linux-test-project/ltp | [COPYING](tests/external/ltp/upstream/COPYING) |
| **Abseil C++** | `20260817.0` | Apache-2.0 | https://github.com/abseil/abseil-cpp | [LICENSE](tests/external/abseil-cpp/upstream/LICENSE) |
| **GoogleTest** | `1.18.0` | BSD-3-Clause | https://github.com/google/googletest | [LICENSE](tests/external/googletest/upstream/LICENSE) |
| **Google Benchmark** | `1.10.0` | Apache-2.0 | https://github.com/google/benchmark | [LICENSE](tests/external/benchmark/upstream/LICENSE) |
