# 外部 Linux 内核接入实验

第一阶段验证 Linux 能否把 AArch64 用户态交给 VMIA 执行，并在系统调用、缺页、进程切换之后恢复。通过专用测试入口启动外部内核。常规 VMIA 实例继续使用内置内核，本轮没有新增 CLI 选项，也没有运行中换内核的能力。

## 边界和所有权

- Linux 在 Wasm 内运行，负责装载 ELF、管理页表、处理系统调用和缺页、调度进程。VMIA 只执行 EL0。宿主无需模拟 EL1 指令。
- `runtime/worker/external_aarch64.h` 定义同步调用。调用者传入寄存器、按访问类型解析页的回调、可选的中断检查以及指令预算。正常返回给出停止原因和已完成指令数。SVC 返回下一条 PC，缺页保留原 PC 和故障地址。宿主错误返回负数，调用者终止本轮执行。
- Worker 调用已有的 `aarch64_lift_block` 和 `ir_interp_run`。每次提升一条指令以定位故障。数据访存复用 `NommuSpace` 的 47 位稀疏窗口和解释器 TLB。跨页标量写入先确认两页都可写。回调拥有页帧，返回后丢弃窗口，下一次进入时重新读取当前页表。
- `tests/wasm/linux/bridge.c` 适配测试内核的寄存器布局和四级页表。只支持 4 KiB 页和一个 vCPU。缺少访问位、写权限或脏位时交回 Linux。两个 Wasm 模块各有线性内存，同一轮内按物理地址共用副本，返回时回写允许写入的副本。多核同时访问会破坏这种假设。

## 复现

在仓库根目录执行。需要 Zig 0.15.2、Python 3 和 Node。离线 CPU 测试已接入 `check_build.sh` 的 V 项，独立运行方法如下。

```sh
out=$(mktemp -d)
sh tests/wasm/linux/build.sh "$out"
```

这一步构建 CPU、静态 AArch64 init 和 initramfs。Node 通过 WASI 检查指令预算、中断、跨页写入失败及重试、SVC、BRK、取指越界和错误页帧。如果没有 Node，脚本只构建并报告跳过执行。

完整 Linux 启动测试另外需要支持 JSPI 的 Node、npm 和下列固定版本的测试依赖。建议满足软件包要求的 Node 24.20 或更新版本。本机 Node 24.3 启用了实验性 JSPI，npm 给出版本警告。

```sh
out=$(mktemp -d)
npm install --prefix "$out/deps" --ignore-scripts --no-save --no-audit --no-fund \
  binaryen@132.0.0 unkernel@0.3.0-261211-8c60aa6
sh tests/wasm/linux/run.sh "$out"
```

测试使用上述包提供的 Linux 7.3.8+ 预构建 Wasm 镜像和 Node 启动器（包声明 MIT AND GPL-2.0-only）。Binaryen 用于在临时目录反汇编和重新组装。依赖、内核镜像和生成产物均留在仓库外，不进入 VMIA SDK。

`kernel.py` 校验镜像 SHA-256 和函数布局，移除原用户态执行函数，用 `vmia.run` 导入连接 VMIA。测试启动器先构造默认导入表，此时可能报告 `vmia.run` 尚未解析，随后由 `boot.mjs` 注入 CPU，在实例化前完成绑定。测试检查导入、SVC 序列、两处高地址写故障、用户程序输出和关机状态。

原镜像按 48 位构建。实验脚本仅调整静态 ELF、栈、mmap 和 brk 相关函数中的部分地址常量，VMIA 独立拒绝大于等于 2^47 的访问。生产方案需要从内核源码配置统一的 47 位 TASK_SIZE，并在源码层提供 CPU 接口。不能据此认定所有 Linux 地址分配路径均已覆盖。

## 已验证的范围

macOS arm64 上运行了原生 CPU 接口测试和 Node/Wasm 启动测试。静态 PID 1 分别向 0x20000000 和 0x400020000000 写入 41 和 42，跨系统调用读回，确认在 2^47 处的固定映射失败。clone 创建子进程后，子进程触发写时复制并经管道传出 99。父进程验证收到 99、wait4 取得正常退出状态且自身仍读到 42，最后关机。一次运行观察到 20 次 CPU 入口、13 次 SVC、6 次缺页和 123 条已执行的用户态指令。父子调度顺序不固定，这个测试不保证覆盖阻塞唤醒。

还没有验证通用发行版、原生 Linux 对照、浏览器、iOS 或 Apple 硬件虚拟化后端。没有实现跨平台快照或热迁移。当前逐指令执行和整页复制适合验证语义，不能据此估算应用性能。下一步优先从源码固定内核接口和地址上限，再评估共享物理内存和跨调用的页表失效机制。

## 回归检查记录

在 macOS arm64 上，`check_layout.sh`、原生 AddressSanitizer 和 UndefinedBehaviorSanitizer 接口测试、Wasm 接口测试及独立 Linux 启动测试通过。用同一内核和 V 项生成的 CPU 连续启动三次，均正常关机。

完整的 `check_build.sh --only V` 在已有的 `ir_wasm_diff cfg` 测试失败。用 `git archive 72edf0d1 runtime tests/wasm` 提取未修改的基线，运行 `sh tests/wasm/ir_diff.sh "$out" 1 3000`，两边均在第 2702 例报告同一差异（fuel=2 时解释器 PC 为 0x1040，Wasm 为 0x1020）。未修改该后端。本机没有设置 VMIA_TEST_ROOTFS，常规 BusyBox 对照没有执行。

另行运行了 V 项的 SDK 打包和离线安装测试，单线程与多线程 guest 均通过。
