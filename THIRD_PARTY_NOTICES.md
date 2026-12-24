# Third-Party Notices

VMIA itself is licensed under the [MIT License](LICENSE).

Third-party files retain their own licenses. The runtime and its build toolchain
supply code to release archives. The conformance suites and experimental
patches are distributed in source checkouts only. Keep the license texts,
copyright notices and disclaimers with redistributed copies.

Runtime imports and test suites record their sources and digests in
`UPSTREAM.txt`. The xterm import pins the two npm tarballs and individual
files. SoftFloat includes local changes documented beside the sources.

---

## 1. Runtime Vendored Libraries (`runtime/third_party/`)

| Component | Version | License (Selected) | Repository | License File |
| --- | --- | --- | --- | --- |
| **Mbed TLS** | 3.6.8 (`v3.6.8`) | Apache-2.0 *(dual Apache-2.0 / GPL-2.0-or-later; VMIA selects Apache-2.0)* | https://github.com/Mbed-TLS/mbedtls | [LICENSE](runtime/third_party/mbedtls/LICENSE) |
| **Zstandard (decoder)** | 1.5.7 | BSD-3-Clause *(dual BSD-3-Clause / GPL-2.0; VMIA selects BSD-3-Clause)* | https://github.com/facebook/zstd | [LICENSE](runtime/third_party/zstd/LICENSE) |
| **Berkeley SoftFloat** | 3e | BSD-3-Clause | http://www.jhauser.us/arithmetic/SoftFloat.html | [COPYING.txt](runtime/third_party/softfloat3/COPYING.txt) |
| **musl** *(wasm32 SDK only)* | 1.2.5 | MIT | https://musl.libc.org | [COPYRIGHT](runtime/third_party/musl/COPYRIGHT) |
| **virglrenderer** | 1.1.0 | MIT, BSD-2-Clause, BSD-3-Clause, BSL-1.0 and Khronos Apache-2.0 | https://gitlab.freedesktop.org/virgl/virglrenderer | [COPYING](runtime/third_party/virglrenderer/COPYING), [file notices](LICENSES/virglrenderer.txt) |
| **xterm.js** | `@xterm/xterm` 6.0.0, `@xterm/addon-fit` 0.11.0 | MIT | https://github.com/xtermjs/xterm.js | [LICENSE](runtime/third_party/xterm/LICENSE), [LICENSE-addon-fit](runtime/third_party/xterm/LICENSE-addon-fit) |

---

The generated OpenGL declarations use `gl.xml`, copyright 2013–2026 The Khronos Group Inc., under Apache-2.0. The Apache 2.0 text is included in the Mbed TLS license file listed above.

The [virglrenderer file notices](LICENSES/virglrenderer.txt) include the
individual MIT copyright holders, Michael Ringgaard's iovec routines
(BSD three-clause), Yann Collet's xxHash (BSD two-clause) and the C11
thread compatibility headers (Boost Software License 1.0).

### Compiler and C runtime components

The [Zig 0.15.2 notices](LICENSES/zig.txt) cover the Zig runtime, Linux musl,
Windows MinGW-w64, wasi-libc including cloudlibc, musl and emmalloc, and
unwind support. They are bundled together across targets. The actual subset
depends on target and link options. The WASI and Linux musl copyright files
in this distribution are identical.

Release archives and the SDK include the runtime notices. Web bundles also
include runtime license texts. Guest programs, root filesystems and other
content supplied by the packager require a separate distribution review.

The following test-suite links refer to the source checkout.

## 2. External Conformance Test Suites (`tests/external/`)

These components are used solely as external test harnesses and test dependencies to measure Linux syscall conformance (`tests/external/README.md`). They are not part of VMIA's runtime distribution.

| Component | Version | License | Repository | License File |
| --- | --- | --- | --- | --- |
| **gVisor syscall tests** | `release-20261130.0` | Apache-2.0 | https://github.com/google/gvisor | [LICENSE](tests/external/gvisor/upstream/LICENSE) |
| **Linux Test Project (LTP)** | `20260930` | GPL-2.0-or-later, GPL-2.0-only, LGPL-2.1-or-later and file-specific build-tool terms | https://github.com/linux-test-project/ltp | [COPYING](tests/external/ltp/upstream/COPYING) |
| **Abseil C++** | `20260817.0` | Apache-2.0 | https://github.com/abseil/abseil-cpp | [LICENSE](tests/external/abseil-cpp/upstream/LICENSE) |
| **GoogleTest** | `1.18.0` | BSD-3-Clause | https://github.com/google/googletest | [LICENSE](tests/external/googletest/upstream/LICENSE) |
| **Google Benchmark** | `1.10.0` | Apache-2.0 | https://github.com/google/benchmark | [LICENSE](tests/external/benchmark/upstream/LICENSE) |


The LTP import includes GPL-2.0-only tests, such as `mseal01.c`, alongside
GPL-2.0-or-later tests. Its ujson implementation and headers use
LGPL-2.1-or-later. See `tests/external/ltp/LGPL-2.1.txt` and
`tests/external/ltp/GPL-3.0.txt` in the source distribution. Build helpers
such as `config.guess` carry their own GPL terms and Autoconf exceptions.
Preserve file headers, including the upstream spelling in `setreuid06.c`
and `setreuid07.c`. The component labels above summarize the imports.

## 3. Source patches and optional builds

- `runtime/host/darwin/unicorn-2.1.4-shared-x86.patch` targets
  [Unicorn 2.1.4](https://github.com/unicorn-engine/unicorn/tree/2.1.4)
  (GPLv2, see `LICENSES/Unicorn-2.1.4.txt` and the upstream file headers).
  The Rosetta release script rejects the optional static Unicorn build.
  Distributing a custom build with this backend requires separate review
  of the combined work and corresponding source.
- `tests/elf-runtime/jsc-seal-pages.patch` is a test patch against
  [WebKit ExecutableAllocator.cpp](https://github.com/oven-sh/WebKit/blob/260715a0e77977c474982a6ab55253d77a6bd466/Source/JavaScriptCore/jit/ExecutableAllocator.cpp).
  Its upstream context carries Apple's two-clause BSD terms reproduced in
  `LICENSES/JavaScriptCore.txt`.
