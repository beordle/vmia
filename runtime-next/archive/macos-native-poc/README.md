# 已归档的 macOS 原生探针

冻结状态，不参与构建，不随后续重构维护。原来在 `experiments/macos-native-poc/`，归档前最后一个包含它和 `suite.py --backend macos-poc` 的提交是 `4250e78`；要运行它，检出那个提交。

## 这是什么

正式 macOS worker（`runtime/macos/`）之前的概念验证：一个签名的 `run` 程序在 App Sandbox 里原地执行 Alpine 3.21.3 AArch64 的 BusyBox 和 musl，用构建期生成的改写表（`rewrite_x18.py` 生成 `x18_patches.h`）替换使用 `x18` 的指令。`interrupt.elf` 和 `--check-interrupt` 测试宿主信号打断 ELF 循环时 `x18` 的值；`--check-sandbox` 对照沙箱内外的原始 Darwin `open`；`--thread-fixture` 运行四个预先构建的 musl 线程测试程序。

`build.sh ALPINE_ARM64_ROOTFS THREAD_FIXTURE_DIR` 在本目录生成 `run`、`interrupt.elf` 和 `x18_patches.h`。它使用 Xcode clang 和本机 Rust 工具链中的 `rust-lld`，改写表绑定到 Alpine 3.21.3 的 BusyBox 和 musl。

## 文件

| 位置 | 内容 |
| --- | --- |
| `run.c`、`entry.S`、`hotloops.S`、`guest_futex.*`、`guest_signals.*` | 探针本身 |
| `interrupt.S`、`x18-test.c` | `x18` 中断实验 |
| `rewrite_x18.py` | 生成改写表 |
| `Info.plist`、`sandbox.plist`、`jit.plist` | 签名配置 |
| `build.sh`、`smoke.py` | 构建和冒烟测试 |
| `tests/elf-runtime/suite_excerpts.py` | 从 `suite.py` 删除的适配器代码 |

同时从 `tests/elf-runtime/suite.py` 删除的接口：`--backend macos-poc`、`--poc-dir`，和只在探针上运行的用例 `rewrite.x18-interrupt`。`isolation.raw-open`、`isolation.inherited-fd` 在 `macos-runtime` 上走 `check_runtime_isolation`，`isolation.windows-appcontainer` 走 `check_windows_isolation`，都不依赖探针，保留不变。

## 原文档

以下内容原样取自归档前的 `tests/elf-runtime/README.md`，其中的路径按原位置解析。

| ID | 通过条件 | 运行环境 |
| --- | --- | --- |
| `rewrite.x18-interrupt` | 测试确认宿主信号发生在 ELF 循环里。当前 Mac 的物理 `x18` 读回 `0`，改写后读回 `12345` | macOS ARM64 原型，独立寄存器实验 |
| `isolation.raw-open` | 对同一个新建文件，正常进程能用原始 Darwin 调用打开，worker 内的同一调用返回 `EPERM` 或 `EACCES` | macOS PoC 和新版 App Sandbox worker |

Python 3.9 或更新。旧版 `macos-poc` 适配器使用归档原型构建的可执行文件、配套的 `interrupt.elf` 和签名配置。测试适配器读取 BusyBox 的 `PT_INTERP` 来准备输入，PoC 通过继承的 FD 接收两个 ELF。改写表绑定到 Alpine 3.21.3 ARM64 样本，入口校验两个 ELF 的 SHA-256。

从本工作区根目录运行：

```sh
python3 tests/elf-runtime/suite.py \
  --backend macos-poc \
  --rootfs work/mac-linux-smoke/arm64-rootfs \
  --poc-dir experiments/macos-native-poc \
  --control-dir work \
  --thread-fixtures work/elf-runtime-fixture-build \
  --repeat 5 --json work/elf-runtime-test-results.json
```

线程 ELF 需要与原型的改写表来自同一次构建。

来自 `tests/elf-runtime/THREADING.md`：

归档的 Mac PoC 可用同样的四个 ELF 重建。脚本使用 Xcode clang 和本机 Rust 工具链中的 `rust-lld`。

```sh
sh experiments/macos-native-poc/build.sh "$rootfs" "$fixture_dir"
```
