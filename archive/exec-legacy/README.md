# 已归档的执行路径：Unicorn 加 AOT

冻结状态，不参与构建，不随后续重构维护，不保证能与当前代码一起编译。归档前最后一个包含它的提交是 `aa450d0`；要运行它，检出那个提交。

## 这是什么

macOS worker 曾经可以链接一份外部的 ARM64 Unicorn 2.1.4（`ELFRUN_UNICORN=… sh runtime/build.sh`）。链接后，固定地址 `ET_EXEC` 改由 Unicorn 解释执行，并可叠加：

- 一份 Unicorn 补丁（调度预算、软件 TLB 直写、整数 `LDP/STP` 快路径、跳转缓存探测）；
- 加载时 AOT：扫描只读可执行映射，把有界整数循环编译成原生区域；
- 离线 AOT 包（`elfrun aot-pack`，`ELFRUN_AOT_PACK`）和 RocksDB 缓存（`aot_cache.py`）；
- 热分支轨迹编译（`ELFRUN_HOT_TRACES`，设计见 `runtime/TRACE_COMPILATION.md`）。

默认构建从不包含它。同架构的影子翻译引擎（`runtime/macos/fixed_native.c`，`PERFORMANCE_HANDOFF.md` 的"路线 B"）在同一组负载上快 4 到 10 倍，之后固定地址 ELF 一律走影子引擎。归档的决定和范围见 `runtime/refactor/01-engines.md` 的 1.3。

## 文件

| 位置 | 内容 |
| --- | --- |
| `runtime/macos/fixed_elf.c`、`fixed_elf.h` | Unicorn 执行后端 |
| `runtime/macos/fixed_aot.c`、`fixed_aot.h` | 加载时 AOT 和离线包 |
| `runtime/macos/unicorn-2.1.4-block-budget.patch` | Unicorn 补丁 |
| `runtime/aot_cache.py` | 离线包的 RocksDB 缓存 |
| `runtime/TRACE_COMPILATION.md` | 轨迹编译的设计 |
| `tests/elf-runtime/fixtures/fixed_aot_aarch64.S` | `rewrite.fixed-aot-arm64` 的测试程序 |
| `tests/elf-runtime/suite_excerpts.py` | 从 `suite.py` 删除的用例代码（`rewrite.fixed-aot-arm64`、Claude 版本用例的 AOT 部分、`loader.fixed-arm64` 的轨迹部分） |

同时删除的接口：`elfrun aot-pack` 子命令；环境变量 `ELFRUN_UNICORN`（构建）、`ELFRUN_FIXED_AOT`、`ELFRUN_AOT_PACK`、`ELFRUN_AOT_EXPORT`、`ELFRUN_HOT_TRACES`、`ELFRUN_FIXED_NATIVE`；worker 的第 6 号启动描述符；`suite.py --unicorn`、`bun_jsc.py --unicorn`、`claude_startup.py --mode aot/pack`。

## 原文档

以下内容原样取自归档前的文档，其中的相对链接按原位置解析。

### 来自 `runtime/README.md`

#### Fixed-address AArch64 ELF on macOS

The optional Unicorn backend runs low-address `ET_EXEC` images through the signed worker. The loader retains the ELF guest virtual addresses in its load plan and the initial auxiliary vector. It stores the image at a separate host address and gives the translator access to registered guest ranges. Linux `svc #0` enters the existing Linux ABI and Darwin providers. Memory protection changes invalidate translated mappings. The worker retains App Sandbox and its existing JIT entitlement.

This route supports process startup with a fixed image below 4 GiB, with an optional `ET_DYN` interpreter from the rootfs. It currently uses the worker's 16 KiB page granularity. Translated pthreads share the guest mappings and FD table. The worker switches CPU contexts under the process lock and releases the lock during blocking host I/O. Native fork children can exec a translated ELF and retain their guest descriptors and working directory. The native PIE path continues to handle its existing profiles. The opt-in build statically links the supplied ARM64 Unicorn library. [Unicorn API](https://github.com/unicorn-engine/unicorn/blob/2.1.4/include/unicorn/unicorn.h) · [Unicorn license](https://github.com/unicorn-engine/unicorn/blob/2.1.4/COPYING)

```sh
ELFRUN_UNICORN="$unicorn" sh runtime/build.sh "$build" "$rootfs"
"$build/elfrun" run --rootfs "$rootfs" /usr/local/bin/claude --version
```

The `$unicorn` directory contains `include/unicorn/unicorn.h` and `lib/libunicorn.a`. The Claude regression uses the manifest-pinned Linux ARM64 musl release 2.1.334. [Fixed-address ELF regressions](../tests/elf-runtime/README.md#固定地址-elf-与原版-claude-code)

For multithreaded guest performance, the worker can also use the AArch64 block-budget extension built from Unicorn 2.1.4. The engine checks the scheduling budget at translated block boundaries and emits worker callbacks only for AOT entry addresses. Apply the extension in a clean Unicorn 2.1.4 checkout. [Unicorn 2.1.4](https://github.com/unicorn-engine/unicorn/tree/2.1.4)

The fixed-address worker can fold unconditional AArch64 forward branches into one translated region within an aligned 256-byte window on the same guest code page. The region shares one entry check and one budget unit. Backedges and indirect entries go through their normal checks. This mode is used when the translated worker has no AOT block callbacks. Each translated instruction records its own guest PC, and writes to the region's byte range invalidate it.

The same worker can train conditional branches from their actual unlinked exits and retranslate a dominant edge into that region. See [Adaptive trace compilation](TRACE_COMPILATION.md) for the profile, publication and exit rules.

Eligible AArch64 indirect and cross-page direct branches probe Unicorn's existing per-CPU jump cache through a shared generated dispatch routine. With 1 KiB internal pages, the hash uses aligned instruction-position bits within each page group. A hit checks the guest PC, execution mode, translation flags and tracing state before branching to the translated block. The normal lookup handles misses and BTI-capable CPUs. Code writes and address-map changes use Unicorn's existing cache invalidation.

For ordinary loads and stores in the serialized AArch64 worker, a software TLB hit performs the host access and continues. The slow path checks for a requested exit after the memory helper, using the inline access address to recover the guest instruction. Block entries still observe pending requests and consume the scheduling budget. The generated entry prologue binds the budget pointer for the current execution run and every entry commits its decrement to memory.

With this extension, the worker also registers private read-write image data, the stack, and private anonymous data for direct stores. A matching software TLB entry lets generated ARM64 code execute a host store using the cached mapping. Cross-page accesses and pages with executable permissions use the existing checked write path. Mapping changes discard the old TLB entries, and a write overlapping translated executable bytes invalidates the corresponding blocks.

Little-endian AArch64 integer `LDP/STP` with 64-bit operands can check the full 16-byte span in one software TLB probe and issue a host pair instruction. The pair tags admit reads from non-executable RAM and writes to registered private RAM. Addresses with less than 8-byte alignment, page crossings, executable pages and instrumented accesses use the original ordered element helpers. Both loads must complete before either destination register is committed.

```sh
git -C "$unicorn_src" apply "$PWD/runtime/macos/unicorn-2.1.4-block-budget.patch"
cmake -S "$unicorn_src" -B "$unicorn_build" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES=arm64 -DUNICORN_ARCH=aarch64 -DUNICORN_BUILD_TESTS=OFF \
  -DBUILD_SHARED_LIBS=OFF -DCMAKE_INSTALL_PREFIX="$unicorn"
cmake --build "$unicorn_build"
cmake --install "$unicorn_build"
```

#### Load-time AOT for fixed ARM64 ELF

Set `ELFRUN_FIXED_AOT=1` on the launcher to enable this path in a Unicorn-enabled worker. Before guest execution, the worker searches the read-only executable mappings of the fixed image and its interpreter. It joins bounded integer loops with internal forward branches into regions of up to 1,024 instructions and publishes them in a separate `MAP_JIT` mapping. When Unicorn reaches an eligible guest PC, the worker passes the guest registers and flags to the native region and resumes Unicorn at the original exit PC.

The worker maps up to sixteen guest integer registers and twenty-four 128-bit guest vector registers per region to caller-saved host registers. The emitter preserves NZCV and supports integer AdvSIMD arithmetic, variable shifts and bitwise operations. Scalar loads and stores with immediate offsets use an invariant base, a constant pointer step or a positive register-provided stride with an invariant end pointer. The worker checks the full access span and rejects address wraparound before entry. Loops with a counter check at the header can branch out early and resume at the exact destination. Counted `DC ZVA` loops use the emulated CPU's zero-block size and the same range validation.

The worker also builds guarded regions of up to 96 instructions around compiled inner loops and bitset walks. Internal backedges stay in native code. A region can use a validated guest page to translate scalar and indexed vector loads and stores. The emitter checks the effective address and access width before each access, then uses the corresponding host page and offset. An address outside the page resumes at the original guest instruction. Basic blocks debit the running thread's scheduling budget, and an exhausted region resumes at the next guest block. Unicorn handles other instructions. Changing a source mapping invalidates overlapping compiled regions. `ELFRUN_TRACE=1` reports compilation time, region executions, zeroed bytes, invalidations, and nested-region exits. [AOT regression](../tests/elf-runtime/README.md#固定地址-arm64-elf-的加载时-aot)

##### Offline packages and RocksDB

```sh
"$build/elfrun" aot-pack --rootfs "$rootfs" /usr/bin/program > program.aot
ELFRUN_AOT_PACK="$PWD/program.aot" "$build/elfrun" run --rootfs "$rootfs" /usr/bin/program
```

`aot-pack` compiles inside the signed worker and exits before guest execution. The package uses a versioned ARM64 format with mapping-relative offsets, exact guest instruction bytes and position-independent host text. The worker rebinds offsets to the current mappings and verifies each record and its canonical host instructions before execution. Rejected packages fall back to local compilation. The same `ELFRUN_AOT_PACK` setting works with `run --instance`.

For a persistent host cache, install the optional `rocksdict` package in a Python environment. The store indexes packages by their SHA-256 and uses the same validated worker entry point.

```sh
key=$(python3 runtime/aot_cache.py --db "$cache" import program.aot)
python3 runtime/aot_cache.py --db "$cache" export "$key" > exported.aot
python3 runtime/aot_cache.py --db "$cache" run "$key" -- \
  "$build/elfrun" run --rootfs "$rootfs" /usr/bin/program
```

Keep Unicorn-generated blocks in the current engine. The portable package contains regions compiled by this runtime's AOT compiler.

### 来自 `tests/elf-runtime/README.md`

### 固定地址 ARM64 ELF 的加载时 AOT

`rewrite.fixed-aot-arm64` 在签名 macOS worker 中对照纯 Unicorn 和加载时 AOT。两个 `ET_EXEC` 用不同的指针寄存器、计数寄存器和分支写法验证批量清零，同时检查越权访存和只反复清零同一块时的回退。报告分别记录 AOT 编译时间和两条执行路径的热循环时间。`app.claude-version-arm64` 用原版 Linux ELF 记录实际命中次数。

回归还验证跨 70 多条指令的多基本块区域、用高位客机寄存器做标量读写和指针递增、离线包在新进程与实例中的命中，以及客机字节或生成代码不一致时重新编译。调度用例在 `clone` 前后走同一个忙等块，兄弟线程执行超过一个调度时间片的 AOT 循环后，须从正确地址恢复并唤醒主线程。`pack=hit` 应同时报告 `scanned_words=0`。

整数 SIMD 用例在标量计数每次减二的循环中跨越九个向量寄存器，验证双 lane 结果及 NZCV，覆盖首次编译与离线包命中。指针循环用例使用运行时步长和非对齐的结束位置，验证末次写入及只读页上的回退。

嵌套循环用例使用寄存器索引的向量读写。页内版本须一次完成整个区域，跨页版本从原访存 PC 继续，写只读页须收到客机故障。兄弟线程的用例还验证嵌套区域耗尽时间片后能准确恢复。

位集合遍历用例验证逐位清除、`RBIT` 与 `CLZ`、带扩展的索引运算以及写回，整个循环由离线包一次执行。

```sh
python3 tests/elf-runtime/suite.py --backend macos-runtime --unicorn "$unicorn" \
  --case rewrite.fixed-aot-arm64 --case loader.fixed-arm64 --repeat 3 --json fixed-aot.json
```

ARM64 Linux 可用 `--backend linux-native --case rewrite.fixed-aot-arm64` 验证原生结果。

在本机的 Apple Silicon macOS worker 和 ARM64 Linux 对照中，三组种子各运行两轮，结果全部通过。macOS 每次记录 10,795 至 11,601 次 RWX 写入检查和 40 至 42 个实际失效的翻译块。整条命令的中位耗时分别为 8.25 秒和 42.1 毫秒，包含进程启动、DFG 编译、JS 执行和 Wasm。样本有调度波动。

同一 Bun ELF 在两端各完成六次分段测试。macOS worker 从启动到首条 JS 输出的中位数为 925 毫秒，ARM64 Linux 为 22.9 毫秒。DFG 预热中位数分别为 1.02 秒和 12.2 毫秒，稳态中位数为每次迭代 957 纳秒和 14.3 纳秒。计时样本和原始写入、失效计数保存在报告中。

`hot-trace` 先让一个 `B.cond` 学习常走的一边，再反转后校验退化和重训。它还在 RWX 页改写热路径指令与分支自身，检查失效后按新指令执行。`alternating` 交替执行两条边，要求训练在有限样本内结束且没有发布特化区域。 [轨迹模型](../../runtime/TRACE_COMPILATION.md)

在同一台 Mac 上，用链接同一份 Unicorn 的两个 worker 对照普通私有数据页是否启用直接写入。单页 `STR` 循环的线程 CPU 时间中位数从每轮 40.3 ns 降到 5.63 ns。原版 Bun 的三个种子中有两个热循环更快，线程 CPU 时间中位数从每轮 1,226 ns 降到 633 ns。并发宿主负载下的启动到退出墙钟结果波动较大。

固定地址后端的计数来自 Unicorn 翻译缓存。原生 `MAP_JIT` 路径仍在验证固定地址重定位，Bun 的 JSC 初始化会比较保存在数据段的绝对地址和运行时计算出的地址。
