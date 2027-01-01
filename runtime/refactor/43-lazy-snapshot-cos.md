# 43. 跨宿主惰性快照恢复、COS 统一懒加载与毫秒级启动架构

> 相关设计：[11-snapshot.md](11-snapshot.md)、[34-fetch.md](34-fetch.md)、[34-wasm.md](34-wasm.md)、[39-aot.md](39-aot.md)

## 1. 背景与目标

传统快照恢复（eager restore）在进程恢复第一条指令前，必须把整份快照文件（数十 MB 到数 GB）完整下载并拷贝进 guest 内存，导致冷启动延迟高、冷页流量浪费大。早期 legacy 运行时只在 Linux 上硬编码了 `userfaultfd + S3`，无法覆盖 macOS、Windows 和浏览器 WebAssembly。

本方案的目标是建立一套**宿主无关、跨架构/跨宿主互通**的惰性恢复与块存储架构：

1. **全宿主惰性恢复**：同一份快照格式与 `core/snapshot/lazy` 分页状态机，覆盖 Linux、macOS（含 Rosetta x86-64）、Windows、WebAssembly（Node.js / 浏览器）。
2. **无兼容模式双向迁移**：不修改原生宿主（Linux / macOS Rosetta / Windows）的 47 位 `core` 虚拟地址布局，由 Wasm 侧分页窗口原生承载 47 位地址，实现 **Rosetta / Linux / Windows ↔ COS ↔ Wasm** 无损双向迁移。
3. **统一 COS Lazy 块存储**：将**快照内存页**、**`ELFROOT3` rootfs 镜像块**、**AOT `.wasm` 代码模块**统一到 COS Range / 内容寻址模型上按需拉取。
4. **毫秒级冷启动与 Post-copy 演进**：结合按使用次序重排、多层预取与双层执行（IR 解释器 0ms 起跑 + AOT `.wasm` 异步接管），并让 `SnapshotSource` 抽象平滑演进到实时 post-copy 迁移。

---

## 2. 核心分层架构（已实现）

### 2.1 层次划分

```text
                    +---------------------------------------------------+
                    |  CLI / Embedder (--lazy, --remap, vmia.mjs)       |
                    +-------------------------+-------------------------+
                                              |
                    +-------------------------v-------------------------+
                    |  core/snapshot/snapshot.c                         |
                    |  kernel_snapshot_restore_source(restore, source)  |
                    |  读内存池之前的记录和池的目录，池的内容用到才读    |
                    +-------------------------+-------------------------+
                                              |
            +---------------------------------+---------------------------------+
            |                                                                   |
+-----------v--------------------------+              +-------------------------v-------------------+
|  SnapshotSource (随机读抽象)          |              |  core/snapshot/lazy.{h,c} (宿主无关状态机)  |
|  - SnapshotMemorySource (内存)        |              |  - 排序 chunk 表 (冷页表的一项最多 64 KiB) |
|  - PosixSnapshotFileSource (pread)   |              |  - MISSING -> FETCHING -> READY / DROPPED   |
|  - Win32SnapshotFileSource (ReadFile)|              |  - 瞬态错误重试                              |
|  - SnapshotHttpSource (HTTP 206+ETag)|              |  - fault / ready / drop / rearm / drain     |
|  - WasmSnapshotImportSource (JS导入)  |              |  - mm.c / guest_memory.c 生命周期联动        |
+--------------------------------------+              +-------------------------+-------------------+
                                                                                |
            +-----------------------+-----------------------+-------------------+-------------------+
            |                       |                       |                                       |
   +--------v--------+     +--------v--------+     +--------v--------+                     +--------v--------+
   | host/linux      |     | host/posix      |     | host/win32      |                     | host/wasm       |
   | userfaultfd     |     | macOS SIGBUS +  |     | PAGE_NOACCESS + |                     | GuestPaged 软件 |
   | (自动回退POSIX) |     | vm_remap 原子填 |     | VEH + 暂停填页  |                     | 拦截 + Fetch    |
   |                 |     | + 管道分页线程  |     |                 |                     | Worker (SAB)    |
   +-----------------+     +-----------------+     +-----------------+                     +-----------------+
```

### 2.2 关键实现文件

| 模块 | 文件 | 职责 |
| --- | --- | --- |
| 惰性分页器 | `runtime/core/snapshot/lazy.{h,c}` | chunk 表管理、并发去重（`MISSING/FETCHING/READY/DROPPED`）、重试、`drop`（munmap/MADV_DONTNEED 裁剪与分裂）、`rearm`（mprotect 重布防）、`drain`、`prefetch`、`step`。 |
| 内存池 | `runtime/core/snapshot/pool.{h,c}`、`core/snapshot/codec.{h,c}` | 冷页的内容：分组、压缩、去重，读的时候按组解码（5.3 节）。 |
| 流式恢复入口 | `runtime/core/snapshot/snapshot.{h,c}` | 新增 `kernel_snapshot_restore_source()`；冷页表在 lazy 模式下只登记，不取内容；`finish_memory` 统一 `arm_all`；`restore_tmpfs` 兼容 `--remap` 挂载点。 |
| 内存/IO 钩子 | `runtime/core/guest.h`、`core/mm/mm.c`、`core/mm/guest_memory.c`、`core/fd/file_io.c` | `guest_memory_ready`（内核读写与直读前自动补页）、`guest_memory_lazy_drop`（覆盖映射/释放/丢弃）、`guest_memory_lazy_rearm`（权限变更）。 |
| HTTP/COS Range | `runtime/core/fetch/fetch.{h,c}`、`core/snapshot/http_source.{h,c}` | `fetch_range` 支持 `Range: bytes=start-end`、`If-Match: ETag`、`206 Partial Content`、`Content-Range` 解析；`412` 返回 `-LINUX_ESTALE`，`503`/网络错误自动重试。 |
| POSIX / macOS 适配 | `runtime/host/posix/snapshot_lazy.{h,c}`、`host/darwin/shadow_x86_64.c`、`worker/darwin_x86_64.c` | `PROT_NONE` 布防；macOS 下用 `vm_remap` 原子覆盖页，并在 shadow 翻译页无 `VM_PROT_EXECUTE` 时自动去掉 `PROT_EXEC`；信号处理器经异步信号安全管道交给独立 pager 线程拉页。 |
| Linux / Win32 适配 | `runtime/host/linux/snapshot_lazy.{h,c}`、`host/win32/snapshot_lazy.{h,c}` | Linux 优先 `userfaultfd`（无权限时回退 POSIX 适配器）；Windows 用 `PAGE_NOACCESS` + VEH。 |
| Wasm 适配 | `runtime/host/wasm/snapshot_lazy.{h,c}`、`host/wasm/guest_stdio.{h,c}`、`worker/wasm_x86_64.c`、`embed/js/vmia.mjs` | Wasm 导出 `vmia_snapshot_take`，导入 `snapshot_size`/`snapshot_read`；标准流 0/1/2 按 `KERNEL_SNAPSHOT_FILE_HOST_STREAM` 跨宿主互通；JS 侧提供 `vmia.snapshot()` 与 `vmia.snapshotSource()`。 |

---

## 3. 无兼容模式的 47 位双向迁移（Rosetta ↔ COS ↔ Wasm）

### 3.1 为什么不做原生宿主的兼容模式
快照保存的是 guest 的逻辑虚拟地址（`MM_ARENA_PROGRAMS = 0x400000000000`，栈和 mmap 在 `0x500000000000` 下方），进程内存里存有大量指向这些 47 位地址的指针，恢复时地址不可重定位。强行把 Rosetta/Linux 压进 128 MiB 低地址窗口会破坏原生 ABI 兼容性且容易和宿主映射冲突。

正确做法是**让 Wasm 侧原生承载 47 位 `core` 地址布局**（地址空间见 [34-wasm.md](34-wasm.md) 第 4 节）。

### 3.2 `GuestPaged` + 64 MiB 稀疏高地址段（已实现）
最新 `main` 的 Wasm 内存模型是 4 GiB 平铺分页窗口（`GuestPaged`，64 KiB 块，4 KiB 软件页保护与 COW）。直接把平表扩到 47 位需要 $2^{31}$ 项（不可行）。

我们的实现（`runtime/arch/window.h`、`runtime/core/mm/guest_paged.{h,c}`、`runtime/host/wasm/memory.{h,c}`）：
- **低 4 GiB**：继续走原有 `GuestPaged` 平表，正常 `vmia run` 零开销、零回归；
- **4 GiB 以上（47 位高地址）**：按 **64 MiB 对齐的高地址段（`GuestPagedBand`，`core/mm/guest_paged_bands.h`）**按需创建独立 `GuestPaged` 子表（段按基址散列，常数时间找到；不可访问的预留不建段，段里什么都没映射时段就走，见 [34-wasm.md](34-wasm.md) 第 4.0 节"4 GiB 以上"）：
  - 每个 64 MiB 段包含 1024 个 64 KiB 块 + 16384 个 4 KiB 页，表本身仅占 **28 KiB**；
  - 典型 Linux 进程（程序段 + 栈/mmap 段）只用到 2–3 个高地址段，总页表开销仅 **56–84 KiB**；
  - 通过 `GuestWindow.high_window` 和 `GuestPaged.high_paged` 两个可选回调，所有 `GuestPaged` 能力（零页共享、写时复制、fork 共享、软件页保护、shared memory、`mremap`）在 47 位高地址上全部天然工作；
- 恢复快照时 `wasm_space_enable_64bit()` 自动切换到标准 47 位 `MmSpace` 布局（`MM_ARENA` / `MM_ARENA_END`、`use_window_arena = 0`），并在 `fork` 时由子进程继承。

### 3.3 跨宿主细节处理
- **标准流互通**：`host/wasm/guest_stdio.{h,c}` 实现 `KERNEL_SNAPSHOT_FILE_HOST_STREAM`，与 POSIX/Darwin/Win32 的 stdin/stdout/stderr 快照格式二进制兼容。
- **挂载点重映射**：不同宿主根文件系统和 `/tmp` 类型不同（如 Rosetta 为 `darwin-dir`，Wasm 为 `imagefs + tmpfs` overlay），恢复时传 `--remap / --remap /tmp`，`restore_tmpfs` 对被 remap 且本地无对应 tmpfs 的条目跳过；而 `/dev/shm` 在所有宿主均为内置 `tmpfs`，其中的文件随 `SNAPSHOT_TMPFS` 无损跨宿主迁移。
- **XSAVE AVX 噪声位**：Rosetta 在 `--cpu x86-64-v2` 下宿主 `XSTATE_BV` 可能带 AVX 位；`wasm_x86_64.c` 在确认快照 CPU 模型 $\le$ `x86-64-v2` 后剥离该宿主扩展位，保留完整 512 字节 x87/SSE 现场。

---

## 4. 统一 COS Lazy：内存页 + 镜像 + AOT 代码块

| 资源类型 | 当前状态 | COS Lazy 方案 |
| --- | --- | --- |
| **快照内存页** | **已实现** | 恢复只读元数据，内存按组（5.3 节）按需 HTTP `206 Range` + `If-Match: ETag` 拉取。 |
| **rootfs 镜像（`ELFROOT3`）** | **已实现**（`KernelImageBlockCache` + **1 MiB 默认 COS 网络块** + 4 MiB 连续合并 + `vmia.imageSource`） | 内存页表保持 64 KiB，COS 网络块默认对齐 **1 MiB**（契合 CDN 分片缓存且支持 2–4 路并发拉取）。实测 8.0 MB Alpine 3.21.3 `alpine.pack` 仅发 **4 次 Range**（从 64 KiB 的 32 次压到 4 次）、拉取 3.83 MB，**节省 52% 流量**。 |
| **AOT `.wasm` 代码块** | **架构已原生懒加载**（`aot_load`） | 启动仅拉取 `aot.index`；按最多 **2048 块/模块**（`IR_WASM_MODULE_BLOCKS`，Alpine minirootfs 仅 5 个模块、gzip 后 1.0 MB）拆分，执行命中时先由解释器兜底，后台 `compileStreaming` 填进 `WebAssembly.Table` 后热切换。 |

### 4.1 取回的块，一个实例一份（`embed/js/blocks.mjs`）

pack 的块取回来以后留着，核心里的块缓存（16 MiB，`core/fs/imagefs.c`）放不下时不用再取。以前每个 worker 各留各的：
0 号最多 256 块，每个辅助 worker 最多 128 块，四个 worker 共 640 MiB，同一块留几份。一个 32 位 Windows 游戏的渲染进程里
有 573 块（515 MB），其中不同的只有 422 块。

现在一个实例一份，最多 128 块（128 MiB，`imageSourceAsync` 的 `maxBlocks` 可改，至少 32 MiB：一次读最多 4 MiB，几个
worker 同时读要都放得下）。它在一个 `SharedArrayBuffer` 里，辅助 worker 收到的是同一个；没有共享内存时是普通的
`ArrayBuffer`。缓冲一开始就有整个大小，写到的页才占内存。

- 每个槽三个字：哪一块、几个 worker 正在从它拷（或正在写它）、上次用的时刻。读先占住槽再核对一次是哪一块，拷完放开；
  腾出的是没人占着的槽里最久没用的。都占着就不留这一块，读照样完成。
- 辅助 worker 先占槽再发同步请求，别人要同一块就等它，不各取一次：辅助 worker 睡着等，0 号 worker 用 promise 等
  （`Atomics.waitAsync`，没有就每 5 ms 看一次），它的事件循环照转。等到头（30 秒）或那个请求失败，就自己取。
- 0 号 worker 的请求是异步的，取回来才占槽，所以没有人睡着等它的事件循环。它先发了请求、辅助 worker 又要同一块时，
  这块取两次；它的字节到了就放进另一个槽，马上能用，不管辅助 worker 的请求后来怎样。
- 几个 worker 用同一份块，就要是同一个版本：辅助 worker 的请求也核对 `ETag`（服务器让这个来源看到时）。以前它们
  不核对。不同时可能是浏览器缓存里的旧块，带 `If-Match` 再问一次（这样的请求不走缓存），还不同或 412 才是 `-ESTALE`。
- 服务器不认 `Range`、把整个文件发回来，是错（以前当成那一块）：两种 worker 都要求字节数正好是要的那么多。
- 惰性恢复读快照也用这样一份。有共享内存时 0 号 worker 和辅助 worker 是同一份（`snapshotSource` 不给 `readRange`，
  只给 `url`）；没有共享内存时 0 号 worker 走异步的那条路（`snapshotSourceAsync`）。

**检查。** `tests/wasm/range_blocks.mjs`：缓存本身（替换的次序、占着和正在写的槽、等一块等到或等不到、失败的请求、
旧的 `ETag`、四个线程同时要一块只有一次请求、四个线程边读边替换时读到的都对）；再让 guest 的 18 个进程读 72 MiB 文件，
缓存只有 32 块，内容要对，0 号 worker 不为同一块接连取两次。检查 V 用 `vmia.wasm`，`live-wasm-mt-node` 用 `vmia-mt.wasm`。

**没有做的。** 0 号 worker 的异步请求仍是 `no-store`，被替换的块再读时回到服务器，不走浏览器的缓存。

### 4.2 预读（`embed/js/read_ahead.mjs`）

恢复一个 316 MB 的会话快照，`vmia_main` 要一块一块读一千多次，次序大体连续。以前每次是一个同步请求，
每个请求约 0.1–0.2 秒才有第一个字节，在公网上光恢复就要 125 秒，而带宽几乎没用上。

现在一个只管取块的 worker（`read_ahead_worker.mjs`，`Vmia.readAhead()` 启动）跟着读的人走，把后面的块并行取回来，
放进同一份 `RangeBlocks`：

- **谁也不靠它。** 它只是提示：块没取来，或者请求失败，要它的人自己取，错误也由那个请求报。没有共享内存或不能建
  worker 时没有它，别的都不变。它自己的事件循环没有人堵，所以 0 号 worker 可以睡着等它的块。
- **怎么知道读到哪。** 要取一块的人，和第一次用到预读来的一块的人，把块号记进缓存头部的一个环（64 个），再叫醒它。
  环满了丢的是最早的提示。
- **取多少。** 同时跟 16 处读。一次使用接不上任何一处就不预读（大文件系统里多数读是这样），接得上就取后面 2 块，
  以后每次用掉半个窗口再翻倍，最多 16 块，且不超过缓存的四分之一。同时 8 个请求。
- 请求带 `no-store`：Chrome 的 HTTP 缓存对同一个 URL 的几段是一段一段来的，走缓存就并行不起来。`ETag` 照样核对。

**结果**（4 核 Xeon 2.1 GHz，无头 Chromium，一个游戏的页面，公网，第一次打开）：恢复 124.7 秒 → 6.0 秒，到登录页
7 分 26 秒 → 3 分 50 秒。各测一次。

**检查。** `tests/wasm/range_blocks.mjs`：取哪些块的策略；两个线程各读一半慢的源，读到的都对，同一块不取两次，
等自己请求的块不多；再让三分之一的预读请求失败，读到的仍然都对。
整份取完：没有人读也按次序各取一次，有人读的地方先取，失败的补上，一直没有应答就停下、有应答后接着取完，缓存装不下时不做。

**整份取完。** 惰性恢复的快照不必等全部到了才开始，但程序往后走，还是会停下来等一页内存。所以页面把不超过 256 MiB 的快照
在背后全部取完（`snapshotSource` 的 `whole`；`?whole=off` 关掉）：读的人快要用到的块照旧先取，有空就按文件的次序往下取，
而按 5.2 重排过的快照，次序就是第一次用到的先后。它让着读的人：有人在等自己请求的块时不再发新的，平时最多占一半的请求（4 个）。这时缓存装得下整份（比原来的 128 MiB 上限多占内存，多出来的最多是
快照超过 128 MiB 的那部分），一块只取一次。请求失败就停一会儿再从那里接着取，连续 34 次失败（约五分钟，和读的人一样久）后退回只跟着
读的人走，再有块取到时继续，是谁取到的都一样。没有这个 worker（没有共享内存）时照旧用到才取。

实测（200 MB 的会话快照，4 核 Xeon 2.1 GHz、无 GPU，Chromium，空白资料；本机代理限速、每个应答先等 60 毫秒，翻译好的代码
以 zstd 发送；和 `?whole=off` 交替）：

| 线路 | 方式 | 快照的最后一次请求 | 快照的流量 | 进入画面 |
| --- | --- | --- | --- | --- |
| 100 Mbit/s | 整份 | 24.4 秒 | 200 MB | 40.9 秒 |
| 100 Mbit/s | 跟着读 | 43.1、51.4、41.5 秒 | 214、283、225 MB | 39.8、47.9、42.8 秒 |
| 30 Mbit/s | 整份 | 79.0、78.1 秒 | 200、200 MB | 77.0、75.5 秒 |
| 30 Mbit/s | 跟着读 | 83.4、79.5 秒 | 200、166 MB | 76.5、76.0 秒 |

也就是说：线路够快时，快照在画面出来之前就齐了，也不再重复取（缓存装不下时同一块要再取）；进入画面的时刻没有变，快的线路上
等的是 CPU，慢的线路上等的是线路。没有让着读的人时，模拟的 10 Mbit/s 线路上单独一块要等平时的 9 倍；让了以后的倍数只在
模拟里量过（2 到 2.5 倍，3 个后台请求；现在是 4 个）。

**没有做的。** 取回的块不留到下次打开页面；填进客户机内存的块不从缓存里放掉；没有共享内存的页面不预读。

### 4.3 请求失败了怎么办（`embed/js/ranges.mjs`）

一个范围取不来，读它的不是一般的程序，而是 guest 的内存页或文件：没有第二份。以前同步和异步两条路都是失败一次就算
`-EIO`，恢复到一半的实例以 125 退出，已经在跑的 guest 读文件出错。原来以为公网上一位用户打不开页面是这个原因，后来的日志说不是（是 GPU 的能力，63-gpu-snapshot.md 第 8 节）；本机上把线路限到
2.5 MB/s、150 毫秒延迟，两次打开两次都这样（浏览器对其中一个 1 MiB 的请求报 `NetworkError`，原因没有再查）。

现在两条路用同一条规则，和网络文件系统一样再试：没有回答、读到一半断了、408、425、429、5xx，隔 0.25 秒再试，每次加倍，
最多隔 10 秒，从第一次失败起 5 分钟。404、200（不认 `Range`）、412（换了版本）说的是文件本身，再问也一样，马上失败。

- 同步的一方（`requestRange`，`rangeReader` 用）睡着等；没有共享内存就不能睡，也就不再试。这时它占着那一块的槽，
  别人等到 30 秒自己取。
- 异步的一方是 `fetchRange`（`sdk.mjs` 导出），页面的两个按范围读的来源用它。
- 跟着读的人走的预读不再试（整份取完的例外，4.2 节）：它本来就是提示，要那一块的人自己取。

**开始之前要的整份文件也是这样**（`fetchAgain`，`sdk.mjs` 也导出它）：`vmia.wasm`、清单和索引、快照与根的 `HEAD`、
预先翻译的模块。以前其中任何一个断一次，页面就说“没能启动”，或者那个模块的代码这一次都不再用。同样的几种情况再试，同样的
5 分钟（整份取快照的预读也是，以前约 75 秒就停了，网络恢复后没有人再取剩下的）；回答到一半断了也算，所以读取和编译都在它里面做（`read`）。完整取来却不对的（不是 WebAssembly、不是 JSON、摘要不符）
和内存不够不再试；别的源的 `HEAD` 只试 15 秒，因为浏览器对“连不上”和“不许这个页面读”（CORS）说的是同一句话。带 `integrity` 的请求断线和摘要不符，浏览器报的是同一个错误，分不出来，所以第一次照旧交给浏览器（这样才有机器码
缓存，39-aot.md 10.26），失败以后由 `downloads.mjs` 的 `fetchBytes` 自己核对摘要
（不安全的源没有 `crypto.subtle`，只取一次）。每次再试，`worker.mjs` 告诉页面（`waiting`）。

**慢不是失败，页面要说清楚。** 1 MB/s 的线路上恢复 176 MB 的快照：38 秒开始运行，程序要的内存大多还没来，约 250 秒画面才动。
以前封面到 75 秒（`warm.most`）就撤掉，后面是一幅不动的画面，旁边写着“已就绪”，看起来就是坏了。现在整份取的快照把它的块缓存
交给页面（`snapshotSource` 返回句柄，`coming`），页面自己数来了多少：第一个 worker 睡着等块，没有空说。封面的规则见
40-display.md 4.1 节。

**没有做的。** 整个下载的根文件系统（`fetchPack`）只在开头再试，下到一半断了仍然失败；网页自己的脚本由浏览器载入，不再试；
Node 的读取（`hostfs_http.mjs`、`swap_http.mjs`）没有改。等内存的时候 guest 的时钟照走，guest 里的超时可能到期；
实测 300 KB/s 时等了 15 分钟，游戏和它的服务器没有断开，所以没有去停时钟。

### AOT 全速执行与 Lazy 缺页的咬合（设计）
- 未从 COS 拉回的 lazy chunk 在 `GuestPaged.load[] / store[]` 表中保持为 `0`；
- 已拉回的 chunk 指向真实内存，AOT `.wasm` 直接查表零开销读写；
- 碰到未拉回 chunk 时，AOT `.wasm` 查表得 `0` → 走现成 `IR_EXIT_FAULT` 慢路径退回主模块 → 触发 COS Range 拉页填表 → 下一条指令继续全速跑。

**还有没载入的内存时，已载入的那些不付代价。** 恢复之后很长时间里都有没人碰过的块，这段时间里每个慢路径访存
（`wasm_aot_access_common`、解释器的 `memory_read/write`、系统调用的 `guest_memory_ready`）原来都要拿分页器的锁，
再在块表里二分查找，循环的整段检查（`ir_wasm_extent`）则一律拒绝。现在：

- 窗口的页表是答案：每页有没有载入就是 `GUEST_WINDOW_PAGE_LAZY`。`guest_paged_loaded` 不加锁地读它（标记在页的内容写好
  之后以 release 清掉，这里以 acquire 读），没映射的页不算已载入，因为没进表的不可访问保留区可能还有没载入的块。
- 分页器通过 `SnapshotLazyOps.loaded` 先问宿主，只在全部块布防（`armed`）之后问；答 0 只表示不知道，照旧拿锁看块表。
  宿主没有这样的表（Linux、macOS、Windows 由硬件缺页）就不提供它。
- 翻译代码的慢路径先访问，被页表拒绝了才去等载入；整段检查和帧跨度本来就不越过带标记的页，不再另外拒绝。

实测（4 核 Xeon 2.1 GHz、无 GPU 的虚拟机，同一份 582 MB 的地图快照，新旧交替各两轮，关掉绘制，每轮 4 次 12 秒）：
18.9 到 22.7 帧/秒（平均 20.6）变成 35.7 到 45.3（平均 40.3）；不经快照启动的同一个场景是 34.7 到 44.6。
检查：`tests/core/test_snapshot_lazy.c`（`test_ready_asks_the_host_first`）、`tests/core/test_guest_paged.c`（`check_loaded`）。

---

## 5. 毫秒级冷启动与预取机制

### 5.1 浏览器限制与 Stub Wasm 策略
- **硬事实**：浏览器不认对单个 `.wasm` 文件做 HTTP Range 按需执行（`WebAssembly.compileStreaming` 必须拿到完整单模块字节流才能校验实例化），但**完全认对数据（快照页 / rootfs 块）做 HTTP Range**（COS 配置 CORS 允许 `Range`、`If-Match` 并暴露 `Content-Range`、`ETag`）。
- **毫秒级启动组合拳**：
  1. **极小核心 Stub `vmia.wasm`**：把大而冷的模块（如 `virglrenderer`/GPU）拆离核心，核心内核 + IR 解释器压缩后控制在 ~500 KB 级；
  2. **Warm Worker 池**：前端常驻 1 个预实例化好的空白 Worker（或依赖 Cache API / IndexedDB 缓存编译产物），消除首次 50–150ms 的 Wasm 编译开销；
  3. **Tier 0 立即起跑 + Tier 1 异步接管**：IR 解释器 0ms 开跑，Hot AOT `.wasm` 并行 `compileStreaming` 后无缝接管；
  4. **浏览器无阻塞缺页双路径**：
     - **已开 COOP/COEP（支持 `SharedArrayBuffer`）**：执行 Worker `Atomics.wait` + Fetch Worker `fetch(Range)`（已在 Node.js 实跑验证）；
     - **无 COOP/COEP（第三方嵌入页面）**：指令级协作式挂起——缺页时回退 PC 并从 `instance_step()` 返回 `INSTANCE_STEP_WAIT`，JS 侧异步 `await fetch(Range)` 填页后再继续 `instance_step()`（**全程仍是同一个 `vmia.wasm`，不产生任何小 `.wasm` 碎片**）。

### 5.2 按使用次序重排
HTTP Range 只能一次拉取文件里**物理连续**的字节。恢复后先用到的页如果散落在文件各处，公网下 100+ 次串行 Range（每次 RTT 30–80ms）会直接把启动拖到数秒。所以文件里的次序是：

1. 会话的共享对象和各进程的记录。每个进程的几段热页（PC、SP、各线程 TLS、`brk` 顶、信号返回代码的附近，最多 32 段）直接在它的记录里
   （`SNAPSHOT_PAGES`，不压缩），任何恢复都马上放好；其余内存在一张表里（`SNAPSHOT_COLD_PAGES`）。
2. 最后是内存池，内容用到才读（5.3 节）。worker 拍的快照按地址排它，`snapshot_slim --order` 按第一次用到的先后重排它（类 PGO，适合
   “一次快照、千次冷启动”的模板镜像）。

恢复按 1 MiB 的窗口读池之前的部分，所以小快照一两个 RTT 就拿齐记录和热页。

#### 5.2.1 已实现：离线重排（`tools/snapshot_slim.c --order`）

1. **记次序**。`snapshot_pool_trace` 让池把每次读按先后记进 `SnapshotSourceTrace`（`core/snapshot/lazy.h`）：`(偏移, 长度)`，偏移是
   解码后的池里的，与压缩和分组无关。恢复本身和之后所有进程的缺页都从池里读，所以一份记录就是整个会话的次序。记的是要了什么，
   不是网络上取了什么。最多记 2^20 次。只在训练时打开（页面的 `?aot=train`，`node.mjs --aot-regions`），和 AOT 的训练是
   同一次：`vmiaAotTraining()` 多给一个 `order`，每行 `偏移 长度`。
2. **重排**。`snapshot_slim --order READS IN OUT` 把池里的内容按第一次被读的先后排，读过的在前、连成一段，没读过的按原次序跟在后面，
   重新分成 256 KiB 的组压缩；各进程的表里的偏移跟着改，恢复端不用改。它和 zstd 的级别（`--zstd N`，默认 19，0 是不压缩）、
   引用根包（`--rootfs PACK`）能一起用。
3. **根包引用只给没读过的页**。快照里近一半的页和根里某个文件的内容相同（exe、dll），记成包里的偏移就不占快照。但它们在包里
   是散的，开局要用的也这样记，等于把刚排好的又打散，所以读过的页留在池里。
4. **取的一侧不用改**：顺序读由已有的预读（`embed/js/read_ahead.mjs`）放大窗口、并行往前取。

实测（用的是旧格式：每 64 KiB 一块、各自压缩；新格式的大小见 5.3 节，页面上没有重测。一个 32 位 Windows 游戏在 Wine 里，8 个进程的
会话快照，恢复后 1.48 GB 客户机内存；4 核 Xeon 2.1 GHz、无 GPU，Chromium，空白资料的第一次访问，站点在公网上，代码镜像一样；
"到流畅"是第一次测到正常帧率的时刻，每 5 秒左右测一次）：

| 地图快照 | 大小 | 快照的请求 | 到流畅 |
| --- | --- | --- | --- |
| 原来的次序（LZ4） | 556 MB | 626、839 次，654、878 MB（同一块取回两次以上：缓存只有 128 块） | 83 秒内没有；71 秒 |
| 重排，zstd | 383 MB | 160、152 次，167、159 MB，没有重复 | 38、33 秒 |
| 重排，zstd，没读过的引用根包 | 222 MB | 152、182 次，159、190 MB，没有重复 | 38、43 秒 |

停在登录画面的一份（649 MB 变成 235 MB）到流畅约 22 秒，没有测重排之前的。剩下的时间不在快照上：本机从磁盘取也要约 25 秒。

那 1.48 GB 里，按 4 KiB 页算：全零页 0（存的时候就去掉了），和根里文件相同的 680 MB，彼此重复的 23 MB，其余 778 MB
（逐页 zstd 约 170 MB）。

没有做：拍照时就按次序排（不知道次序）；几份次序合成一份；引用根包的快照不记是哪个包，换了包就是错的内容（`--rootfs` 原来就这样，
包和快照要一起发布）；`snapshot_slim` 把整个文件读进内存。检查：`tests/core/test_snapshot_lazy.c`
（`test_trace_remembers_the_order`），V 的 `tests/wasm/snapshot_order.mjs`（两个进程的快照，核对每一块的位置，再立刻、惰性各恢复
一次；那里的工具构建时不带 zstd）。

#### 5.2.2 已实现：按页追踪（`snapshot_slim --pages`）

5.2.1 的次序以表里的一项为单位：一项最多 64 KiB，碰其中一页就整项读，所以记下的是"哪些项被读过"，不是"哪些页被用到"。
运行时不知道、也不去猜里面跑的是什么程序，只能追踪它碰了哪些页。做法是多打开一次：

1. **拆成一页一项**。`snapshot_slim --pages IN TRACED` 把每一页写成表里单独的一项，在池里不和别的页共用（内容相同也各存一份，
   否则分不清是谁读的）。格式不变，恢复端、缺页处理和各宿主都不用改；文件更大，恢复更慢，只用来追踪。
2. **打开一次**，照 5.2.1 记次序。这时每次读就是一页，记录就是按先后的触页轨迹，包含所有进程，也包含系统调用读到的页。
3. **照轨迹合块**。`snapshot_slim --order READS [--rootfs PACK] TRACED OUT` 把地址相邻、第一次被读的先后相差不到 4096 次的页
   合成一项，最多 64 KiB，整个在一组里。读过的和没读过的不放进同一项，也不跨映射。读过的按次序排在池的前面，没读过的跟在后面或引用根包。

实测（也是旧格式；和 5.2.1 同一个游戏；同一个引擎，从本机服务器惰性恢复，4 核 Xeon 2.1 GHz、无 GPU，Chromium，空白资料，到进入画面后 6 秒，
数的是服务器送出的快照字节；每格两次，进入画面的时刻只记了一次）：

| 快照 | 文件 | 取的字节 | 前 8 秒取的 | 进入画面 |
| --- | --- | --- | --- | --- |
| 地图，按块重排（5.2.1） | 241 MB | 184、181 MB | 169、169 MB | 26.1 秒 |
| 地图，按页追踪 | 200 MB | 180、174 MB | 105、128 MB | 24.0 秒 |
| 登录，按块重排 | 240 MB | 95、93 MB | 93、93 MB | 15.9 秒 |
| 登录，按页追踪 | 193 MB | 92、92 MB | 92、92 MB | 15.9 秒 |

也就是说：文件小了约五分之一，开头要取的少了（地图），总共取的只少百分之几，因为这些页大多真的被碰到了。登录那份的训练停在选角色的
画面，进地图用到的页不在轨迹里。

局限：轨迹只代表训练时走过的路，没走到的页照样能读，只是要另外发请求；几份轨迹还不能合成一份；没有标出"第一帧画面之前"
这条界线，只有先后。检查：V 的 `tests/wasm/snapshot_order.mjs`（按页追踪、重排、再惰性和立刻各恢复一次，核对读的字节不多于
碰过的页，并且都在池的开头）。

**共享内存和答得晚的来源。** 可写的共享内存必须在任何进程运行之前全部就位。来源要等（`snapshotSourceAsync`，读返回
`-EAGAIN`）时，恢复本身不能等：`snapshot_lazy_arm_all` 把缺的一次全部请求出去就返回，宿主（`SnapshotLazyOps.settles`）
之后反复调 `snapshot_lazy_settle`，到它返回 0 才让 guest 跑（`instance_step` 的开头，辅助 worker 也等）。不加 `--lazy` 的恢复
在开始之前先取来整个文件（`#primeAsyncSnapshot`）。检查 V 的 `tests/wasm/snapshot_ready.mjs` 对每个 guest 都这样恢复两次。

#### 5.2.3 已实现：只读根文件的共享映射也惰性（WebAssembly）

共享映射（`MAP_SHARED`）的块原来在恢复时全部先取回：否则一个进程先写了，另一个进程后缺页，会用快照里的旧字节盖掉新的。
只读根里的文件（`GUEST_IMAGE_COPY`）没有这个问题，谁也写不了它。但让它缺着，宿主得能服务好每一个读它的人，所以由宿主声明：
`SnapshotLazyOps.lazy_images`。只有 WebAssembly 声明了：每个进程有自己的"未到"标记，字节到齐才清掉，fork 出的子进程继承标记。

别的宿主不声明，照旧先取，各有原因：Linux 用 userfaultfd 时共享页只是 `PROT_NONE`，缺页没有人接，会变成客户机的 SIGSEGV；
POSIX 填共享页要先开放那段地址再拷贝，别的线程能读到零；Windows 的 fork 只是把同一个 section 再映射一次，子进程读到零。
要声明它，先解决这几条。

一起改的两处，在哪个宿主上都对：
- `madvise` 丢弃未到的块时只丢私有内存（`mm_advise`）：共享映射的内容不随 `MADV_DONTNEED` 消失；被拒绝的 `MADV_FREE`、
  `MADV_REMOVE` 也不再丢掉东西。
- `snapshot_lazy_fork` 把来源表一起带给子进程（引用计数，最后一个用的人关闭）。原来只带主来源，子进程读到记在根包或
  上一份快照里的块就失败。

实测（同一张地图快照、同样的服务器）：取的字节从 221 MB（旧引擎，一次，多跑了约 20 秒）降到 184、181 MB。检查：
`tests/core/test_snapshot_lazy.c`（能力开和关、fork 后父进程先退出、三种 `madvise`）。没有做：带真实共享映射、恢复后再 fork 的
端到端测试。

### 5.3 内存池、冷页表和压缩的节（已实现）

快照的大小几乎都是内存。以前每 64 KiB 一块、各自压缩，每个进程的内存又可能在四种节里；现在只有一处，一种写法
（`core/snapshot/pool.{h,c}`，`core/snapshot/codec.{h,c}`）。快照流的格式号因此是 3；不读更早的格式（11-snapshot.md "兼容"）。

**池（`SNAPSHOT_POOL`，35）。** 一份快照一个，是最后一节；会话的所有进程共用它。它是一长串字节，分成一样大的组，每组单独压缩：

| 内容 | 说明 |
| --- | --- |
| `u32` 组的大小，`u32` 组数 | 2 的幂，最大 4 MiB。每组解出来都是这么大，最后一组用零补齐 |
| 每组一个 `u32` | 低 30 位是存储的长度，高 2 位是编码：0 原样，1 zstd，2 LZ4，3 和前面某一组相同（低 30 位是那一组的号，不另存） |
| 各组存储的字节 | 一个接一个；一组在哪里由前面的长度加出来 |

**冷页表（`SNAPSHOT_COLD_PAGES`，26）。** 每个进程一张：`u32` 项数，然后每项 21 字节：`u64` 地址、`u32` 长度、`u64` 解码后的池里的
偏移、`u8` 标志（1：偏移在实例的根包里，不在池里）。偏移与压缩无关，所以重新分组、换编码不影响表的格式。

**拍照的一侧。** worker 的组是 64 KiB，用 LZ4：这时 guest 停着，要快。一段连续的页最多 64 KiB，整个放进一组，放不下就另起一组。
每个进程从新的一组开始，所以两个进程内存相同时组也相同，只存一次（散列找到后再逐字节比较）。压好的组按 256 KiB 一块放在
模块的内存之外（WebAssembly：JavaScript 一侧，单进程的快照也是），内存里只留最后一块。

**发布的一侧。** `tools/snapshot_slim.c` 把池解开，重新分成 256 KiB 的组，用 zstd 19 压缩，可以同时按使用次序排（5.2 节）。

**读的一侧。** 打开时只读目录并核对：长度不出这一节，"相同"只能指前面真有内容的一组。立刻恢复按池里的次序读，每组解一次；
惰性恢复缺一段（表里的一项）取一组、解一组，刚解过的 8 组留着，邻近的缺页不用再取再解。

**其余的节。** 描述符、映射、GPU 资源等 4 KiB 到 512 MiB 的节整节压缩，变小了才用：节的标志加 `SNAPSHOT_PACKED`（位 8），内容是
`u64` 原来的大小、`u8` 编码、压缩的字节。各节自己不再压缩（63-gpu-snapshot.md 的 GPU 内容写的是原样）。会话的每个成员在放进会话时
同样处理。

**为什么是组。** 相邻的页内容相像，一起压缩才看得见。组越大越小，但缺一页要取、要解的也越多。用旧格式的快照离线重排量出来的
（一个 32 位 Windows 程序在 Wine 里的会话，1.48 GiB，其中冷页 849.6 MiB）：

| 池 | 大小 | 比 |
| --- | --- | --- |
| 64 KiB 的块，zstd 6（以前） | 165.7 MiB | 1 |
| 256 KiB 的组，zstd 19 | 138.9 MiB | 0.838 |
| 1 MiB 的组，zstd 19 | | 0.817 |
| 4 MiB 的组，zstd 19 | | 0.774 |

取 256 KiB：再大只多省 2 到 6 个百分点，一次缺页却要取、要解 4 到 16 倍。解一组 0.21 毫秒（原生，1254 MB/s）。另外三个程序的快照，
256 KiB 的组比以前的块小：Python 10%，Node 12%，Redis 21%。上面那个会话的其他节在 zstd 19 下从 24.5 MiB 变成 11.2 MiB。

**没有做的。** 压缩前按 8 字节错位重排（byte shuffle）只让 Node 的快照再小 17%，别的 0 到 3%，先不做。
**新格式端到端。** 同一个会话的两份已发布的快照，转成新格式再重排：停在地图里的 199.7 MB 变成 156.8 MB，停在登录画面的
192.8 MB 变成 155.2 MB，在无头 Chromium 里都恢复到能用。worker 自己存的大小没有变（Python 程序 15.7 MB 对 15.6 MB，
差在 0.5% 以内）：省下的都在发布的一侧。原生 Linux x86-64、4 核虚拟机、新旧交替各 4 次：这个 Python 程序拍照 113–117 毫秒
对 114–145 毫秒，立刻恢复到第一行输出 84–93 毫秒对 99–105 毫秒，慢的约 10 毫秒没有细查。
**没有跑过的。** macOS、Windows、iOS、ESP32 只编译过。
检查：`tests/core/test_snapshot_pool.c`、`test_snapshot.c`、`test_snapshot_lazy.c`，V 的 `tests/wasm/snapshot_*.mjs`，F 的 `fuzz_snapshot_restore`。

### 5.4 三层预取策略与 4 个工程防线

1. **L1 确定性工作集预取**：重排过的快照，先用到的内存在池的开头连成一段（5.2 节），由预读并行取；同时流式编译 Hot AOT `.wasm`。
2. **L2 缺页局部性合并预取**：触发同步缺页时，将相邻连续未加载块合并进同一 HTTP Range（64 KiB → 256 KiB，几乎零额外 RTT）；检测到连续顺序访问时自适应放大窗口（256K → 512K → 1M）。
3. **L3 后台空闲预取**：走已预留的 `snapshot_lazy_step()` 低并发补齐剩余热块。
4. **4 个防踩坑机制**：
   - **Urgent 抢占 + 在途去重**：传输层双优先级队列，前台缺页永远抢占后台预取；复用 `MISSING → FETCHING → READY` 状态机，撞到在途 `FETCHING` 块直接等待不重发 Range。
   - **浏览器 RSS 预算阀**：因 Wasm 线性内存只涨不缩，后台预取达到 RSS 预算（如 64–128 MB）即停止，冷页永不主动拉。
   - **命中率负反馈熔断**：监控 `预取后实际访问块 / 总预取块`，对随机访问区域（命中率 < 20%）自动将预取窗口缩回 64 KiB。
   - **一实例一 Worker 硬回收**：实例迁走或退出时直接 `worker.terminate()`，由操作系统 100% 回收 Wasm 线性内存、页表与全部 AOT JIT 代码页，再由 Warm Worker 池补充新实例。

---

## 6. 增量快照与 Post-copy 实时迁移演进

### 6.1 引用式增量快照（消除双向迁移的 `drain` 浪费）
再拍快照时没有拉回的冷页不放进 guest 内存：默认从源快照读出来、写进新快照自己的池（自包含），要求增量时写成引用。规则在 11-snapshot.md "恢复之后再存"。

演进方案：**基于 `GuestPaged` `dirty[]` 位图的 COS 引用链**——拍快照时只上传本轮改脏的块（例如 128 KB），未修改的冷块在快照索引里直接写源快照引用 `(cos_key, etag, offset)`。回迁到 Rosetta / Linux 时只传增量 diff，冷页继续由目标端按需从原 COS 对象拉取。

### 6.2 简单 Post-copy 迁移
`SnapshotSource` 抽象天然覆盖 post-copy：
- 将 `SnapshotSource.read(offset, len, out)` 从「COS HTTP Range」替换为「向源端 / Relay 发送 `FETCH_PAGE(vaddr)`」；
- 前台缺页走 Urgent 通道立刻拉回，后台 `background_fetch` 线程顺次拉完剩余页（或源端主动 pre-push）；
- 全部补齐后 `missing_count == 0` 切回零开销直通路径，源端下线；若 post-copy 期间源端断链，按 `ops->fatal` 终止或回退至最近 COS checkpoint。

---

## 7. 可插拔策略架构（Policy Pluggability）

为避免把具体云存储、启发式预取或浏览器限制写死在 `core/snapshot/lazy.c` 中，所有策略层均遵循 VMIA 的 **Ops 回调表**风格，实现为可独立替换、可组合、可按宿主/场景插拔的接口：

| 策略维度 | 抽象接口（vtable） | 内置/可选实现 | 替换方式 |
| --- | --- | --- | --- |
| **数据源（去哪拉）** | `SnapshotSource`（已实现：`read` / `size`） | `MemorySource`、POSIX `pread`、Win32 `ReadFile`、COS HTTP `206 Range + ETag`、Wasm JS Fetch Worker、未来 **Post-copy `FETCH_PAGE` 源端拉取**、**增量 Overlay 链式源** | 初始化 `snapshot_lazy_init` 时注入 |
| **缺页机制（怎么拦/怎么填）** | `SnapshotLazyOps`（已实现：`arm` / `fill` / `fatal`） | Linux `userfaultfd`、POSIX/macOS `SIGBUS + vm_remap`、Win32 `VEH`、Wasm `GuestPaged` 软件拦截（同步 SAB / 协作式 `INSTANCE_STEP_WAIT`） | 各宿主 worker 启动时注入 |
| **预取决策（拉多少、什么时候停）** | `SnapshotPrefetchPolicy`（已落地：`core/snapshot/lazy.h`，`on_fault` / `on_idle` / `on_prefetch_done`） | 默认 `NULL`（纯按需单块）、内置 `SnapshotSequentialPrefetch`（邻近块 Range 合并，HTTP 默认 1 MiB 窗口） | 通过 `snapshot_lazy_set_policies()` 注入 |
| **预算与回收（内存红线怎么守）** | `SnapshotBudgetPolicy`（已落地：`core/snapshot/lazy.h`，`allow_prefetch(bytes)`） | 默认 `NULL`（无上限）、内置 `SnapshotByteBudget`（达到字节预算后自动停止后台预取） | 通过 `snapshot_lazy_set_policies()` 注入 |
| **代码执行层（解释 vs AOT）** | `ExecTierPolicy` | `InterpOnly`、`BootInterpThenAot`（0ms 解释器起跑 + 热模块流式 `compileStreaming` 接管）、`AotProfileRecord`（录制热点反馈给离线编译） | `--debug aot=off\|stats\|profile` 与 `aot_load` 回调 |

### 核心原则
1. **`core/snapshot/lazy.c` 只管机制不管策略**：核心层只维护 chunk 状态机（`MISSING → FETCHING → READY / DROPPED`）、并发去重与重试、`mm.c` 生命周期一致性；**不写死**预取窗口大小、不写死 RSS 阈值、不写死网络协议。
2. **默认策略安全降级**：任何可选策略指针为 `NULL` 时自动退化为最保守、零假设行为（纯按需单块拉取、无后台预取、无重排），保证单元测试和离线本地文件恢复零依赖。
3. **策略可观测与可灰度**：每次 `on_fault` / `on_prefetch` / `on_hit` 统一记入 `SnapshotLazyStats`（缺页次数、预取命中率、合并 Range 次数、节省字节数、P99 缺页延迟），便于在真实公网与移动端对比不同策略组合。

---

## 8. 已知局限与待办（诚实评估）

1. **47 位 AOT 内联双窗口快速路径已落地（`IR_WASM_ABI = 5`；`bands` 后来换成了不分高低地址的按页连续内存段，39-aot.md 10.24 节）**：
   - 在 `IrWasmContext`（`arch/ir/wasm.h`）增加 `bands[2]`（两个 64 MiB 高地址段内联缓存，槽 0 存程序/数据段，槽 1 存栈/mmap 段），`arch/ir/wasm.c` 的 `host_address` 对 `>= 4 GiB` 地址优先内联命中 `bands[0..1]` 直接查 `GuestPaged` 页表，未命中或 COW/Lazy 时才走 `vmia_aot_access` 并自动回填缓存；
   - 实测 `tests/snapshot-lazy/test_wasm_aot_47bit.mjs`：2000 轮 Alpine `busybox sh` 算术循环命中 **11,340,833 个 AOT 块**（`1152.4ms -> 675.5ms`，`1.71×` 加速，与 32 位 `shloop` 跨模块跳转瓶颈一致），快照恢复后命中 **1,030,689 个 AOT 块**。
2. **模块拆分粒度权衡**：每个 `.wasm` 实例都有页对齐原生代码开销、实例元数据和跨模块跳转惩罚（`return_call_indirect`）；不能按页拆，须保持 2048 块/模块或按热点粗粒度分桶。
3. **小进程 64 KiB 块放大效应**：1.5 MB 的小 Alpine `busybox` 进程工作集高度集中，纯按需 64 KiB 块仅节省 7%–24% 流量；Lazy 的主要收益场景是几十 MB～数百 MB 的大进程（Python / Node / JVM 等）。
4. **~~macOS Rosetta 忙循环信号 steering~~（已修复）**：在 `host/darwin/shadow_x86_64.c` 的 `on_fault` 中放宽 `SIGTRAP` 判定为 `info->si_code == TRAP_TRACE || (ts->__rflags & 0x100)`（Rosetta 2 在 `RFLAGS.TF` 单步陷阱时 `si_code` 可能不为 `TRAP_TRACE`），无需退回单线程轮询即可在纯 CPU 忙循环中稳定拍照；`tests/snapshot-lazy/run_rosetta_alpine.sh` 已实跑通过（`froze at "tick 3 sum=102", resumed 9 ticks -> done sum=1326, eager==lazy`）。

---

## 9. 自动化测试矩阵与验证状态

| 测试套件 | 路径 | 验证内容 | 当前状态 |
| --- | --- | --- | --- |
| 布局与依赖检查 | `sh runtime/tools/check_layout.sh` | 检查 include 边界与 `sources.txt` 注册 | **已通过** |
| Mini COS 惰性回归（Native + Wasm） | `tests/snapshot-lazy/run.sh` | 本地零依赖 `mini_cos.py` 验证 HTTP `206 Range`、`503` 重试、`412 ETag` 失效；覆盖 macOS `SIGBUS+vm_remap` 与 `wasm32-wasi`/Node Fetch Worker | **已通过**（Native + Wasm 双通过） |
| Wasm 真 Alpine COS 惰性恢复 | `tests/snapshot-lazy/run_wasm_alpine_cos.sh` | 真 Alpine 3.21.3 `busybox sh` 在 `vmia.wasm` 拍快照 → 上传 Mini COS → 新 `vmia.wasm` 经按需 `206 Range` 惰性恢复并续跑校验 | **已通过**（`range_reqs: 129 -> 8`, `done sum=935`） |
| Rosetta CLI 直连 COS URL 惰性恢复 | `tests/snapshot-lazy/run_rosetta_cos_url.sh` | 真 Alpine 3.21.3 忙循环拍照 → `PUT` 至 Mini COS → 删除本地 `.snap` → `vmia restore --lazy http://127.0.0.1:<port>/bucket/rosetta.snap`（1 MiB `SnapshotSequentialPrefetch`）直接恢复续跑 | **已通过**（`froze at "tick 3 sum=102", resumed 9 ticks -> done sum=1326, range_reqs=9`） |
| Rosetta ↔ COS ↔ Wasm 双向迁移 | `tests/snapshot-lazy/run_rosetta_wasm_roundtrip.sh` | 无兼容模式原生 47 位 Rosetta 写 `/dev/shm/mig.txt` + 内存变量 → Mini COS → `vmia.wasm` 惰性恢复（129 次 Range）修改文件与内存 → Mini COS → Rosetta `--lazy` 恢复并校验最终状态 | **已通过**（`FINAL_MEM=xx-rosetta-secret-42+wasm+rosetta`, `FINAL_FILE=stage1:rosetta\|stage2:wasm\|stage3:rosetta`） |
| Rosetta 真 Alpine 忙循环拍照 + 惰性恢复 | `tests/snapshot-lazy/run_rosetta_alpine.sh` | 真 Alpine 3.21.3 忙循环下经 Rosetta TF 单步 steering 冻结拍照，对比 `--eager` 与 `--lazy` | **已通过**（`snap=1525689B, done sum=1326, eager==lazy`） |
| Wasm 47 位布局 AOT + 快照恢复 | `tests/snapshot-lazy/test_wasm_aot_47bit.mjs` | 在 47 位 `core` 布局（`0x400000006000` / `0x4fffff764000`）录制 profile、`vmia_aot_build` 构建 ABI v5 内联双段模块、验证运行与快照恢复后的 AOT 执行 | **已通过**（`run_aot_blocks=11340833, restore_aot_blocks=1030689, 1152.4ms -> 675.5ms (1.71x)`） |
| Wasm `ELFROOT3` rootfs COS Lazy | `tests/snapshot-lazy/test_wasm_rootfs_cos.mjs` | 8.0 MB Alpine 3.21.3 `alpine.pack` 托管在 Mini COS，`vmia.wasm` 零整包下载经 1 MiB COS 块 + 4 MiB Range 合并按需 HTTP `206 Range` 启动执行 | **已通过**（`pack=8029315B, served=3835011B, saved=52%, range_reqs=4`） |
| 跨平台构建 | `build_linux.sh`、`check_build.sh --only C/D/G` | Linux x86-64（含 `userfaultfd`）、Windows x64/ARM64（VEH）、iOS ARM64 | **仅编译通过**（macOS 主机未实跑 Linux/Windows/iOS 二进制） |

## 7. 浏览器真机热迁移、Wasm 软件 `PROT_NONE` 快路径与三条核心不变量

- **Wasm 等价硬件 `PROT_NONE`（`GUEST_WINDOW_PAGE_LAZY = 64`）**：`arch/window.h` 零额外分支拦截；`core/mm/guest_paged.c` 对含 `LAZY` 页 chunk 置 `load[c]=store[c]=0`，热 chunk 保持 AOT/直查表满速；`host/wasm/snapshot_lazy.c` 维护 `LAZY` 与按 64 KiB chunk 切片的 `dirty[]`。
- **零拉取 `fork()` & 共享冷块缓存**：`snapshot_lazy_fork()` 仅克隆剩余 `MISSING` chunk 描述符；`SnapshotBlockCache`（64 KiB × 256 槽 LRU）消除父子重复拉取；`host/posix/snapshot_lazy.c` 通过 `service_pid` 隔离 `fork()` 子进程自服务缺页。
- **通用 parked-syscall 规范化 & 时钟换算**：`kernel_snapshot_prepare_parked()` 复用 `GuestAbi` 重启表；`worker/wasm_x86_64.c` `instance_step()` 将 guest 单调时钟截止时间换算回宿主 WASI 单调时钟。
- **三条核心不变量**：
  1. `ARMED ⇔ MISSING`：`fill` / `drop`（含 `MADV_DONTNEED`）原子伴随解绑，不留悬空 `PROT_NONE` / `LAZY`。
  2. 块可以随处裁开：它的内容按解码后的池偏移取，与压缩的组无关。
  3. 单点生命周期：`mm_reset()`（含 `memory.stack`）由 `core/mm/mm.c` 统一驱动 `guest_memory_lazy_drop_all()`。
- **跨宿主同步与新增能力**：所有宿主写同样的内存池（64 KiB 的组，LZ4，5.3 节）；ESP32 对齐 `GUEST_WINDOW_PAGE_LAZY` 快路径与 `mm_reset()`；`SNAPSHOT_THREAD` v2 序列化 `park.timeout_ns` 以精确保留 parked 相对超时剩余时长；`KERNEL_SNAPSHOT_FILE_PTY = 14`（`core/tty/pty.c`）支持 PTY master/replica 与 Wasm `-t` 控制台快照恢复；修复 macOS `kernel_rwlock_init`/`kernel_mutex_init` 在 `fork()` 后未清零导致的 `kernel_locks_after_fork()` 死锁（Rosetta `run` / eager `restore` / `--lazy` `restore` 后 `fork()` 全部实测通过）。
- **多进程会话快照统一建模（`SNAPSHOT_SESSION`）**：
  - `core/snapshot/session_format.c` 提供宿主无关的 `kernel_snapshot_session_save()`、`kernel_snapshot_session_restore()` 与 `snapshot_session_read_source()`（流式跳过成员页载荷，原生支持多进程 `--lazy` 按需缺页）；
  - `core/snapshot/session_coord.h` 提供放入 `KernelInstanceShared` 的无指针多宿主进程协同状态机 `KernelSnapshotCoord`（冻结 / 采集 / commit-abort / 恢复 barrier），并通过 `Instance.hold_handle`/`fetch_handle` 传递成员镜像，无需额外自定义 IPC；
  - `core/event/shared_pipe.c` 与 `core/tty/pty.c` 在多宿主进程恢复时直接通过 `KernelInstanceShared` 的 `inode` / PTY 槽号重连跨进程管道与 PTY；
  - **全宿主基线统一**：`worker/wasm_x86_64.c`、`worker/esp32_x86_64.c`、`host/darwin/` + `worker/darwin_{x86_64,aarch64}.c`、`worker/linux_x86_64.c`（含多宿主进程与 `--debug window` 单宿主多进程）以及 `host/win32/`（接入 `win32_snapshot_lazy`、`snapshot_source_http_init` 与 `snapshot_session_read_source`）全部对齐到 **同一个内存池和冷页表（5.3 节）+ 多进程 `SNAPSHOT_SESSION` + `--lazy` 按需缺页 + HTTP/COS URL 快照与 `--root http(s)://.../pack` 懒加载 `ELFROOT3` rootfs + PTY / parked 相对超时保留** 同一基线；
  - **原生宿主 COS 懒加载 rootfs**：`core/snapshot/http_source.{h,c}` 提供 `snapshot_http_imagefs_open()`（复用 `KernelImageBlockCache` 1 MiB 块 + `SnapshotHttpSource`），`cli/main.c` 将 `--root http(s)://...` 识别为 `RUN_ROOT_PACK`，macOS（Rosetta + AArch64，实测通过）、Linux（compiled only）与 Windows（compiled only）统一支持直接从 HTTP/COS URL 按需启动 `ELFROOT3` rootfs；热页（`GuestAbi` 的 `PC`/`SP`、`brk`、`tls` 与 `vdso_sigreturn` 附近）写在每个进程的 `SNAPSHOT_PAGES` 里，恢复时马上放好；
  - **macOS AArch64 实机对齐**：移除 `fixed_native.c` `fork()` 后清零 `space->snapshots` 的旧限制，默认 PIE 进程无需 `--debug window` 即可多进程拍照；`snapshot_gate.c` 补齐 `--debug window` 单宿主多进程（`KernelInprocess`）`SNAPSHOT_SESSION` 拍照；
  - **引用式增量快照（免 `drain` 双向回迁，已实现并实测）**：`SnapshotLazy` 支持最多 8 路外部基础源（`SNAPSHOT_LAZY_MAX_BASES`），`core/snapshot/snapshot.c` 新增 `SNAPSHOT_BASE_REF`（23）与 `SNAPSHOT_PAGE_REF`（24），要求增量时（`KernelSnapshotSave.incremental`，`vmia.snapshot({incremental: true})`）未拉取的远端冷页写成引用（不再 `drain`；`SNAPSHOT_BASE_REF` 带源快照的池在文件里的位置，`SNAPSHOT_PAGE_REF` 是那个池里的偏移），恢复端按需回源基础 COS 快照；全宿主（含 Wasm 作为 `src` 和 `dst`）已接线；实测 4 MiB 冷内存进程 `Rosetta → COS base.snap (5.18 MB) → Wasm --lazy → delta.snap (1.07 MB，省 79%) → Wasm / Rosetta 双端 --lazy 恢复` 全通过（`COLD_DONE sum=523775`）。
  - **Post-copy 实时迁移（`VMIAPC01`，已实现并实测）**：`core/snapshot/postcopy.{h,c}` 实现宿主无关的 `VMIAPC01` 协议（首包直推快照的前 512 KiB，记录和热页在前；冷页按需 `OP_FETCH`，结束发 `OP_DONE`）；`host/posix/postcopy_tcp.{h,c}` 与 `host/win32/postcopy_tcp.{h,c}`（compiled only）支持多进程 `SNAPSHOT_SESSION` 并发连接的 `vmia snapshot --exit NAME tcp://HOST:PORT` 与 `vmia restore --lazy tcp://HOST:PORT`；`embed/js/postcopy.mjs` 提供 `servePostCopyTcp` / `connectPostCopyTcp` / `connectPostCopyWs`，`embed/web/serve.mjs` 内置 RFC 6455 `/postcopy?target=HOST:PORT` WebSocket 桥接；自动化回归套件 `tests/snapshot-lazy/run_live_migration.sh`（LM1–LM5）全部实测通过：零 `drain` 增量省 79%、多进程 `SNAPSHOT_SESSION` Post-copy、Rosetta ↔ Wasm TCP 双向 Post-copy、以及 Rosetta → `serve.mjs /postcopy` WebSocket → Wasm Post-copy。
  - 自动化回归脚本 `tests/snapshot-lazy/run_multiprocess.sh` 扩展至 **8 组端到端用例（MP1–MP8 全部 PASS）**：覆盖 Wasm `sh+sleep4` / `4 进程 pipe` / `-t PTY`、Rosetta ↔ Rosetta / Wasm 双向迁移、Rosetta `ELFROOT3` pack → Wasm 同 pack **零 `--remap /`** 迁移、以及 macOS AArch64 默认 PIE + `--debug window` 多进程 `--lazy` 恢复，并在真实 Chromium 浏览器验证 Rosetta 2 进程热迁移（`ROSETTA_MP_DONE`, `status 0`）。
- **剩余已知快照限制**：AF_UNIX / FUSE 不支持快照；Linux / Win64 / ESP32 为交叉编译验证（未在本机实跑）。
