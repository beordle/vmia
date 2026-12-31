# GPU：virtio-gpu 设备在 core，渲染交给宿主

本文是设计加执行记录，也是 WebGL2 和 WebGPU 的评估。显示（Wayland 合成器）见 `40-display.md`。

## 1. 目标和规矩

guest 里没改过的程序用 OpenGL/GLES（以后是 Vulkan），命令序列化后交给宿主上真正的 GPU 执行：macOS 的
Metal、Windows 的 D3D、浏览器的 WebGL2/WebGPU、Linux 的 GL/Vulkan。这是虚拟机里 virgl 的做法，只是
没有虚拟机：

> 浏览器上两条路都通：GLES API 转发（guest 里放我们的 `libEGL`/`libGLESv2`，`42-gles.md`），给没有 Mesa 的
> 根目录和 GLES 程序，装载快；virgl（guest 侧不改，发行版的 Mesa），给桌面 GL 的程序，如 Wine 的 Direct3D
> （第 6 节）。core 的设备、原语表和 `gl.mjs` 两条路共用。

- **guest 侧不改。** Alpine 3.21 的 Mesa 24.2.8 自带 virgl 的 Gallium 驱动（`virtio_gpu_dri.so`，在
  `libgallium-24.2.8.so` 里）和 Venus（Vulkan）驱动的协议。它们只认 Linux 的接口：`/dev/dri/renderD128`
  上 virtio-gpu 的 DRM ioctl，`/sys/dev/char/226:128` 下的设备拓扑。所以 VMIA 要实现的是这个 Linux
  接口，不是某个 GL 库的替身（AGENTS.md："No workarounds for one program"）。
- **语义在 core，写一次。** DRM 文件、GEM 句柄、资源、后备内存和 `mmap`、PRIME 导入导出、等待，这些是
  Linux virtio-gpu 驱动的语义（`drivers/gpu/drm/virtio`），放在 `core/gpu/`。
- **宿主只给原语。** 原语就是 virtio-gpu 设备在 VMM 一侧的那组命令：建/删上下文、建/删资源、挂后备内存、
  传输（to/from host）、提交命令流、栅栏（`core/host_gpu.h`）。

## 2. guest 看见什么

| 接口 | 内容 |
| --- | --- |
| `/dev/dri/renderD128` | 字符设备 226:128，`crw-rw-rw-`（Linux 的渲染节点给 `render` 组；guest 里通常就是 root） |
| `/sys/dev/char/226:128` | 指向 `devices/pci0000:00/0000:00:02.0/virtio0/drm/renderD128`；`device` 是 `virtio0`（`subsystem` → `bus/virtio`），它的上一级是 PCI 设备 1af4:1050（`subsystem` → `bus/pci`，`vendor`、`device`、`uevent` 的 `PCI_SLOT_NAME`）。libdrm 的 `drmGetDevice2` 和 Mesa 的加载器靠这些认设备 |
| `DRM_IOCTL_VERSION` | `virtio_gpu` 0.0.0：没有 fence fd（`VIRGL_DRM_VERSION_FENCE_FD` 是 0.1），Mesa 于是用 `VIRTGPU_WAIT` 等资源 |
| `GET_CAP` / `SET_CLIENT_CAP` | `DRM_CAP_PRIME` = 导入、导出；`DRM_CAP_TIMESTAMP_MONOTONIC` = 1 |
| `VIRTGPU_GETPARAM` | `3D_FEATURES` 1，`CAPSET_QUERY_FIX` 1，其余 0：没有 blob、host visible、context init（以后做 Venus 时开） |
| `VIRTGPU_GET_CAPS` | capset 1（v1）和 2（v2），内容是宿主后端给的 |
| `VIRTGPU_RESOURCE_CREATE` / `RESOURCE_INFO` / `GEM_CLOSE` | 资源是实例的（跨进程、跨 `SCM_RIGHTS`），句柄是打开文件的；后备内存是宿主内存对象（`core/host_memory.h`） |
| `VIRTGPU_MAP` + `mmap` | `MAP` 给假偏移，`mmap` 时 `KernelFileOps.memory_object` 把它换成那块后备内存对象和对象里的偏移（见第 4 节） |
| `TRANSFER_TO_HOST` / `TRANSFER_FROM_HOST` | 在后备内存和宿主资源之间搬像素 |
| `VIRTGPU_EXECBUFFER` | virgl 命令流交给宿主上下文，打开文件第一次用 3D 时建上下文（和 Linux 一样） |
| `VIRTGPU_WAIT` | 资源上还有没完成的提交就等（`NOWAIT` 返回 `-EBUSY`） |
| `PRIME_HANDLE_TO_FD` / `FD_TO_HANDLE` | 导出的 fd 是同一设备的文件，指向同一个资源；Wayland 的 `zwp_linux_dmabuf_v1` 以后靠它把资源给合成器 |

## 3. 宿主原语和后端

`core/host_gpu.h`：

```
capset_info(index) / capset(id, version)          capability sets
context_create(context, name) / context_destroy    一个打开文件一个 3D 上下文
resource_create(resource, 参数, 后备内存, 大小) / resource_destroy
context_attach / context_detach(context, resource) 文件有句柄的资源挂到它的上下文
transfer(context, resource, 方向, level, box, offset, stride, layer_stride)
submit(context, 命令, 长度, fence)                  fence 单调递增，由 core 发
retired()                                          已完成的最大 fence
after(then, of)                                    之前要求的都做完以后调用 then(of)；宿主不排队时没有它
```

后备内存在建资源时就给（Linux 的驱动建完资源立刻 `ATTACH_BACKING`，两者之间 guest 碰不到资源），是
core 用 `host_memory_create` 建、映射在 worker 里的那一块；guest 的 `mmap` 映射同一个对象。传输前 core
`host_memory_fetch`（guest 写过的要先回到 worker 的视图），传输后 `host_memory_publish`，和合成器读
`wl_shm` 缓冲同一套一致性（`40-display.md`）。

`VIRTGPU_WAIT` 比较资源最后一次提交的 fence 和 `retired()`，没到就在设备的 `fence_waiters` 上停下（park，
不占锁）；后端做完一个 fence 就调用 `kernel_gpu_fence_signal` 叫醒它们（第 3.2 节）。

后端：

| 宿主 | 后端 | 状态 |
| --- | --- | --- |
| 浏览器 | virglrenderer（vendored，不改）编进 `vmia.wasm`，GL 调用是 `vmia.wasm` 的导入，由 JS 落到 **WebGL2** | 做了（第 6 节） |
| macOS | virglrenderer 在 ANGLE（Metal 后端）上；或 Venus 在 MoltenVK 上 | 设计 |
| Windows | virglrenderer 在 ANGLE（D3D11 后端）上 | 设计 |
| Linux | virglrenderer 在宿主 EGL 上（`vtest` 协议的服务进程也可以，worker 是静态链接的） | 设计 |

virglrenderer 的 GL 用法只依赖"一个 GLES 3.x 上下文"，所以 macOS、Windows、浏览器共用它，宿主只差在
GLES 从哪来：ANGLE 或 WebGL2。

### 3.1 只有一个线程能碰的 GPU：排队（`vmia-mt.wasm`，已做）

WebGL2 的上下文属于建它的那个 Web Worker，而 guest 的线程跑在好几个 worker 上。原来的做法是把要画的线程搬到
0 号 worker 去调用，于是 guest 画图的线程一边等渲染器，一边占着 0 号 worker。真的 virtio-gpu 不是这样：驱动把
命令放进队列就返回，设备在另一头按顺序做。`host/common/gpu_home.h` 就是这个队列，夹在 core 的设备和后端之间，
两边都不知道它：

- **没有回答的要求**（提交、建和放掉资源、建和拆上下文、挂上和摘下资源）只排队，连同命令的字节；0 号 worker 在两个
  时间片之间按顺序做完。提交会叫醒它，并让它正在跑的时间片提前结束。guest 的线程本来就在 0 号 worker 上时也一样：
  它在系统调用里，拿着内核的锁，而 WebGL 的任何一条命令都可能因为命令缓冲满了停下几十毫秒。单 worker 的
  `vmia.wasm` 走同一条路。
- **有回答的**（`kernel_gpu_ioctl_answers`：能力、blob、传输）仍由那个线程到 0 号 worker 上去问，排在前面的先做完。
- **fence**：渲染器说完成了才公布 `retired`（第 3.2 节），并叫醒停在 `VIRTGPU_WAIT` 里的线程（`kernel_gpu_fence_signal`）。
- **内存**：放掉一个资源时，排在前面的提交还要读它的后备内存，所以 core 把内存交给 `after`，等渲染器放掉以后
  才释放。资源号可以马上重用，因为顺序不变。
- **上限**：等着的提交到 64 个或 8 MB（`host_gpu_home_full`），再提交的线程自己到 0 号 worker 上去做，跑得快的
  程序就这样被拖住。
- **窗口上屏**（`win_present_gpu`）也排在队里（`host_gpu_home_after`）：显示的是前面的提交做完之后的样子。快照保存
  GPU 状态之前先 `host_gpu_home_settle`。
- **程序自己的像素**（`wl_shm`、X11）立刻上屏，因为程序随后就会改写；排着的 GPU 画面先显示完，同一个窗口的先后不会颠倒。
- **页面存的 GL 状态**：`gl.mjs` 的 `prepareSnapshot` 是异步的，和随后的快照之间不能再有命令。`vmia_snapshot_hold` 让
  别的 worker 停在两个时间片之间，并把排着的做完，到快照存好才放开。
- **快照**：GLES 转发的状态由宿主存（显示的设备节）；virgl 的状态整个设备一起存（[63-gpu-snapshot.md](63-gpu-snapshot.md)）；
  Vulkan 上下文还存不了，快照说明原因地拒绝。

排队的提交失败时 ioctl 已经返回 0，和 Linux 一样；它的 fence 照样完成，没有人会一直等。

数字见 [39-aot.md](39-aot.md) 第 10.21 节。`tests/core/test_gpu_home.c`（检查 B）：顺序、字节、fence、失败、上限，和一个
提交、等待、放掉两万个资源的线程与 0 号线程并行（ThreadSanitizer 下也过）。没做：资源的内容仍可能被别的
worker 上的 guest 在提交做完之前改写，这和真的设备一样，要由 guest 等 fence。

### 3.2 fence 要等显卡真的画完（浏览器，已做）

WebGL 的命令只是写进队列，由浏览器的 GPU 进程去做。`gl.mjs` 原来把 `glFenceSync` 当成立刻完成，于是没有人等
显卡：Mesa 每次交换缓冲都等上一帧的 fence，合成器也按它放行，等的却是一个已经"完成"的 fence。GPU 慢的机器上
活越积越多，最后全由下一个必须等答复的调用来等。那时是 virglrenderer 每 16384 条命令问一次的 `glGetError`：0 号
worker 每秒停 0.35–0.52 秒，手里还拿着设备的锁，别的 worker 随后停在锁上，声音断，画面也停。

- **真的 fence**：`gl.mjs` 的 `Fences`。`glFenceSync` 是 WebGL 的 `fenceSync`；`glClientWaitSync` 只看，不等
  （WebGL 的 fence 在页面回到事件循环之后才会变成完成，原地等是等不到的）。有没完成的 fence 时，一个定时器去看，
  完成了就走 WebGPU 已有的唤醒点（`vmia_gpu_wake`）。按做的顺序看，第一个没完成就不再往后看。上下文丢失时
  当作完成：不会再有结果了，没有人应当一直等。
- **不再问 `glGetError`**：它只为写一条 vmia 并不显示的警告（`vmia/units/vrend_decode.c`），浏览器的控制台有
  同样的错误。
- **两个后端共用一排 fence**：设备的 fence 只有一排，GLES 转发和 Vulkan 转发后面还有 virglrenderer，各做各的
  上下文。`core/host_gpu.h` 的 `HostGpuFences`：一个后端还有没做完的，它做完的那个 fence 之上都不算数。原来取两边的较大
  值，会把还没画完的当成完成；同步的后端看不出来。
- **少换上下文**：virglrenderer 问 fence 要先换到自己的上下文，换一次要重发几十项状态。`HostGlContexts.fences_done`
  说完成了几个 fence，没变就不问。
- 读回（`glReadPixels`、`TRANSFER_FROM_HOST`）仍然要等 GPU 做完前面的，但现在前面最多只有程序自己允许的那几帧。

一个 32 位的 Windows 游戏（Wine，Direct3D 8），4 核 Xeon 2.1 GHz、没有 GPU（SwiftShader）的机器上，画面开着，
恢复后 30 到 160 秒：

| | 原来 | 现在 |
| --- | --- | --- |
| 声音断开（各一次运行） | 13 次，其中 10 次 0.44–0.55 秒 | 3 次，在前后两秒里：实例里另一个进程的几个线程占满了 CPU |
| 别的 worker 等内核锁超过 15 ms（12 秒内） | 只换掉假 fence 时 14 次，最长 52 ms | 0 次 |
| 帧/秒（10 秒一次；原来 10 次，现在 5 次） | 12.4–16.3 | 14.6–16.6 |
| 帧/秒，不让 WebGL 画（两轮交替，各 6 次 8 秒） | 46.1–49.2 | 48.2–53.6 |

检查：`tests/web/gl_fences.mjs`（H，Chromium：没画完不算完成、问一次不等、完成时叫醒、放掉的不挡后面的、上下文丢失）
和 `tests/core/test_host_gles.c`（B，两个后端的顺序）。

## 4. `mmap` 的偏移

原来 `KernelFileOps.memory_object(obj, end, ...)` 假设文件偏移就是对象偏移（tmpfs 文件、perf 环）。DRM
文件的偏移是 `VIRTGPU_MAP` 发的假偏移，选的是哪块后备内存，和 Linux 的 `vm_pgoff` 一样。于是这个操作多了
入/出参数 `*offset`：入的是映射的文件偏移，出的是在对象里的偏移；tmpfs 和 perf 原样返回，各宿主的
调用方（Linux、wasm、Darwin、Windows 的 `mmap`）用返回的偏移去映射。

## 5. WebGL2 和 WebGPU 的评估

本容器里的无头 Chromium（Playwright）实测：

| | WebGL2 | WebGPU |
| --- | --- | --- |
| 可用性 | 默认可用：`WebGL 2.0 (OpenGL ES 3.0 Chromium)`，ANGLE → Vulkan（SwiftShader） | 要安全上下文（`http://localhost` 可以，`data:` 不行），无头时要 `--enable-unsafe-webgpu` 等参数；适配器是 SwiftShader |
| 能力 | GLES 3.0；扩展有 `EXT_color_buffer_float`、`EXT_clip_control`、`EXT_depth_clamp`、`OES_draw_buffers_indexed`、`WEBGL_polygon_mode`、`WEBGL_clip_cull_distance`、`WEBGL_multi_draw`、`EXT_texture_compression_*`；最大纹理 8192，8 个绘制缓冲 | 有 compute、storage buffer（每阶段 10 个）、`clip-distances`、`depth-clip-control`、`texture-compression-bc/etc2/astc`、`float32-blendable`、`subgroups` |
| 缺的 | 没有几何/细分/计算着色器，没有 SSBO、image、texture buffer；没有 `glMapBufferRange`、`glGetTexImage`；没有共享上下文 | 不吃 GLSL/SPIR-V，只吃 WGSL；没有共享内存、没有任意的内存映射、对象生命周期和校验都更严 |
| 和 virgl 的距离 | virglrenderer 接受 GLES ≥ 3.0 的宿主，着色器译成 `#version 300 es`；缺的东西它按宿主能力关掉，guest 看到的大约是 GL 3.x/GLES 3.0 | 没有现成的解码器：要写 Gallium 状态 → WebGPU 管线、TGSI → WGSL 的翻译。Venus（Vulkan 序列化）也落不到 WebGPU 上：WebGPU 不是 Vulkan，不吃 SPIR-V |
| 结论 | **先做这个**：复用 virglrenderer 的 13 000 行状态机和 8 500 行着色器翻译，宿主只补 GL 入口 | 长期方向：compute、GLES 3.1+ 的能力要靠它。路线是同一个 core 设备和同一个原语表，后端换成 virgl → WebGPU（着色器走 TGSI → WGSL），不动 guest 和 core |

WebGL2 的三个缺口怎么补（都在宿主的 GL 层，virglrenderer 不改）：

- `glMapBufferRange`：在 C 侧给一块影子内存，读映射先 `getBufferSubData`，写映射在 `glUnmapBuffer` 时
  `bufferSubData`。
- 共享上下文：virglrenderer 每个子上下文要一个与主上下文共享对象的 GL 上下文。JS 层做虚拟上下文：一个
  WebGL2 上下文，对象名字全局，切换上下文时保存/恢复该上下文设过的状态（ANGLE 的虚拟化上下文同理）。
- 扩展名：WebGL 的扩展名翻成 GL 的（`EXT_color_buffer_float` → `GL_EXT_color_buffer_float`），版本报
  `OpenGL ES 3.0`，让 virglrenderer 按 GLES 3.0 宿主初始化。

## 6. 做到哪里了

| 项 | 状态 |
| --- | --- |
| `memory_object` 的偏移 | 做了；所有宿主的调用方都改了 |
| core 的 virtio-gpu 设备 | 做了：`core/gpu/virtgpu.c`；`/dev/dri/renderD128` 和 `/sys` 的拓扑在实例有 GPU（`Instance.gpu`）时出现；ioctl 在 `core/fd/sys_file.c` 分发。`tests/core/test_virtgpu.c` 用记录调用的假后端测了上表每个 ioctl、`mmap` 的偏移、句柄和 PRIME 的生命周期（ASan 下也过）。fork：Linux 的 GEM 句柄属于打开文件描述，fork 后父子共用；只有 M:1 的宿主有 GPU，那里父子本来就共用描述（`tests/core/test_scope.c` 的豁免） |
| wasm 后端（virglrenderer + WebGL2） | 做了（1.3.0，`third_party/virglrenderer/UPSTREAM.txt`），页面要用 WebGL2（`?gpu=webgl2`；WebGPU 上没有）。在 Chromium 里看过：`tests/web/gl_triangle.c` 的 7 个像素对；32 位的 Windows 游戏（Direct3D 8 → Wine 的 wined3d → winewayland → Alpine 的 Mesa virgl）颜色、方向对。检查里还没有它：测试用的根目录没有 Mesa（约 300 MB） |
| GLSL ES 的版本 | WebGL2 只收 3.00。TGSI 译出来的本来就是；virglrenderer 的 blitter 固定写 3.10，由我们的编译单元（`vmia/units/vrend_blitter.c`）换成 3.00，着色器的正文不变 |
| WebGL 的状态 | 做了：`embed/web/gl_state.mjs`。`getParameter`、`isEnabled`、`getError` 这类查询在 Chromium 里要等 GPU 进程答复，每次约 0.1 ms；切换 virglrenderer 的上下文要保存几十项状态，一帧切换许多次，等待占了页面 16–21% 的时间。状态只由我们的命令改变，所以在本进程记一份：查询读它，命令改它。记什么、怎么算出来，以真上下文为准：`tests/web/gl_state.mjs`（检查 H）在 Chromium 里对两边随机发命令，每几条比较全部项目。virglrenderer 每条命令后的 `glGetError` 只为写一条不显示的警告，不问（第 3.2 节） |
| WebGL 上下文的切换 | `embed/web/gl.mjs` 的 `#restore` 只发两个上下文状态里不同的项；线宽是按宽度记一次查询结果（设过的值 WebGL 会收窄，得问它），不再每次切换都问 |
| 一直映射着的缓冲（`GL_ARB_buffer_storage`） | 做了（浏览器）。WebGL2 没有能映射的缓冲，所以宿主可映射的 blob（`VIRTGPU_BLOB_MEM_HOST3D`，`HostGpu.blob_create`）的字节就在模块的内存里，guest `mmap` 到的是同一处；`embed/web/gl_buffers.mjs` 在用到这个缓冲的命令之前，把写过的范围送进 WebGL 的缓冲。没有它时 wined3d 对每次 `Map` 都复制整个缓冲（512 KB）。`tests/web/gl_buffers.mjs`（检查 H）把它画的和手工填的缓冲画的逐像素比；ioctl 的规矩在 `tests/core/test_virtgpu.c`。代价：这些字节存两份。没做：带着这种 blob 拍快照后恢复它的内容（GPU 描述恢复后是已拔出的设备，同其他资源） |
| 浏览器自己的合成 | 页面的画布由浏览器合成。Chromium 没有 GPU 合成时（`chrome://gpu` 的 `gpu_compositing: disabled_software`），每次上屏都要同步读回整个画布，登录画面从 24 帧/秒掉到 11.5。无 GPU 的机器上让 SwiftShader 也做合成：`--use-angle=vulkan --use-vulkan=swiftshader --enable-features=Vulkan --enable-unsafe-swiftshader --ignore-gpu-blocklist`。一帧里仍有约 5 次整屏复制（wine 的交换、画到 OffscreenCanvas、进屏幕的上下文、画屏幕、浏览器合成）；guest 的 GL 和页面的屏幕共用一个 WebGL2 上下文可以省两次，未做 |
| fence | 设备是 0.0 版，没有 fence 描述符；Mesa 于是在提交之后建一个 8 字节的缓冲当 fence，等它不忙。它的 `array_size` 是 0：`RESOURCE_CREATE` 的尺寸合不合理由渲染器说，和 Linux 一样，core 不检查。core 原来拒绝 0，每个 fence 都没建成；Mesa 多数地方容忍，贴图上传超过 64 MB 的限流不容忍，解引用空指针，Wine 从那次 GL 调用里退出，Mesa 的 `TexMutex` 永远锁着，画面停住（`tests/core/test_virtgpu.c` 的 `test_fence_buffer`） |
| 渲染器拒绝的命令 | 有队列的宿主（WebAssembly）和 Linux 一样：`EXECBUFFER` 只报提交的错，执行的错留在宿主。没有队列的后端仍把渲染器的错误当 ioctl 的返回值（`guest/gles`、`guest/vulkan` 用它报错） |
| GLES API 转发 | 设计和路线：`42-gles.md` |
| 合成器收 dmabuf（`zwp_linux_dmabuf_v1`），GPU 资源直接上屏 | 做了（浏览器）：`display/wayland.c` 按 DRM 的 fourcc 收缓冲，`win_present_gpu` 把资源的纹理交给页面画，不经过 guest 内存 |
| 多进程宿主（Linux、macOS、Windows 的 worker）上 virtio-gpu 设备的归属：命令要到实例里唯一拿着 GPU 的那一方 | 未做；M:1 的 wasm 没有这个问题 |
| Venus（Vulkan） | 未做；只对原生宿主有意义，落不到 WebGPU 上 |

## 7. Darwin 客户端的 Metal 加速

物理设备直通默认关闭：不给 `--debug darwin-host-gpu` 时，不将宿主的
`IOAccelerator` 和全局 `IOSurfaceRoot` 直通给客户进程。虚拟设备仍可通过 Metal 执行命令。

- 连接了实例代理的 worker 创建一对 Unix 流套接字，随 `JOB_GPU_CONNECT` 把服务端交给
  supervisor。supervisor 核对连接对端与请求者的进程号、套接字类型，再将连接交给服务线程。
  worker 收到确认前保留两端，回复不携带套接字。这样不需要连接临时目录中的监听路径，
  也避免了早期版本在回复套接字上嵌套传递另一个套接字时出现的并发断连。连接失败返回 -1，worker 不在本进程创建 Metal 设备。
  虚拟 `IOAccelerator` 打开失败时返回 `DARWIN_IO_RETURN_NO_DEVICE`，不分配客户端端口，
  保留下一次打开时重新连接的机会。
- 只有未附着到实例代理的独立进程才返回 `DARWIN_GPU_STANDALONE`，
  允许进程内的 Metal 后端处理命令。此路径同样无需打开物理设备直通。

检查 I 的 `darwin_gpu_proxy.m` 在单个宿主进程内模拟连接失败和成功，使用真实代理和
服务线程。客户端与服务端使用不同的缓冲区句柄。Metal 从共享页的偏移 64 起填充
256 字节，等待 fence 后逐字节检查两个共享页。随后复用同一连接和映射测试局部复制，
并等待服务端释放资源。用例限时 20 秒。

### 7.1 着色器编译和函数列表

`vmia run` 的私有 supervisor 由启动进程 fork 出来，能执行缓冲区填充，但实测无法连接
`MTLCompilerService`。`boot-darwin` 仍在自己的 supervisor 服务 GPU 请求。私有实例
通过启动时建立的专用通道把已验证的连接交给原始启动进程。每个实例增加一个等待连接的线程，
结束时随 supervisor 关闭通道并回收线程。只有连接建立时需要交接，命令和共享页直接走各自的流。

`VMIAMetal` 通过 IOKit 请求 64 KiB 的函数名列表。仅 `GET_LIBRARY_FUNCTIONS` 接受
最多 64 KiB 的带外输出，先写到临时缓冲区，再按实际长度复制到客体，并在回复中给出该长度。
其余方法继续使用原有的内联限制。检查 I 让两个 Shadow 客体在同一实例内执行
`darwin_gpu_guest.c`。各自打开 `IOAccelVMIA`，填充并核对共享页，编译一段着色器，再检查
返回的函数名、长度和尾部未改写的字节。没有 Metal 设备时会报告跳过。

### 7.2 iOS Simulator 的 CoreUI 绘制

`build_macos.sh` 在安装了模拟器 SDK 时还构建 `VMIASimMetal.dylib`。模拟器测试客户端加载它，
在创建 Core Image 上下文前显式调用 `vmia_sim_metal_register`。重复调用保留同一台虚拟设备。
驱动不替换已有设备，不会自动加载到 SpringBoard、Preferences 或图标服务。

检查 I 可单独运行这一项。测试使用只读 RuntimeRoot、独立临时数据和本地构建的客户端，
沿用模拟器显示测试的 `--sandbox none` 和 `--egress deny`。不启动查看器或桌面服务。

```sh
python3 tests/elf-runtime/ios_framebuffer.py "$out/vmia" --metal-only
```

iOS 26.1 的 `iconservicesagent` 在 CoreUI 绘制矢量图标时两次停在相同断点。
对应分支检查 `+[CUIShapeEffectStack sharedCIContext]` 的结果。单进程探针在没有虚拟
Metal 设备时也得到空值。注册后，测试通过该上下文绘制 4×4 红色色块，逐个验证 RGBA，
再用 UIKit 绘制 32×32 的系统齿轮，验证笔画、透明区和中心孔。实测两项通过。

测试只在这个客户端设置 `CI_ENABLE_METAL_DAG=0`，让 Core Image 从源码编译 Metal 着色器。
默认函数拼接还需要 `bitCodeHash` 等接口。本次没有运行完整的桌面测试，尚未验证图标服务
在系统启动中能否绘制图标，也没有验证设置第二次返回。

### 7.3 IconServices 的像素回写

先调用 `+[CUIShapeEffectStack sharedCIContext]` 再注册虚拟设备，iOS 26.1 的同一进程仍会得到
空上下文。测试在第一次请求上下文前注册设备。仅验证 UIKit 齿轮会漏掉另一个问题。
`-[ISGraphicSymbolResource imageForSize:scale:]` 能返回 64×64 的图像对象，但读出
`CGImage` 时 4096 个像素全透明。此时直接读取齿轮的 Metal 纹理，32768 字节中有
27712 个非零字节，对应的 IOSurface 中却没有非零字节。

模拟器的本地 IOSurface 可以使用匿名页。跨进程代理无法通过客体地址访问这些页。
模拟器驱动对页对齐、最大 64 MiB 的单平面二维图像申请可写 Mach 内存条目，保留原地址。
远程服务的 XPC 共享映射已有内存条目。GPU 首先查找原有的 DarwinSurface，随后才
接受映射起点、零偏移、完整大小、行跨度和读写共享权限均符合要求的 Mach 内存对象。
代理按已有的共享纹理协议传递文件描述符，继续使用原来的 Metal 提交及回写路径。

检查 I 的两条命令使用相同的图标客户端。第二条需要已登录的图形桌面，只让
`launchd_sim` 加载远程 IOSurface 服务和客户端。保留帧缓冲配置，避免具名实例的
快照预留区与模拟器共享缓存冲突。两条命令都关闭物理 GPU 直通。

```sh
python3 tests/elf-runtime/ios_framebuffer.py "$out/vmia" --metal-only
python3 tests/elf-runtime/ios_framebuffer.py "$out/vmia" --remote-metal
```

测试依次绘制齿轮、返回箭头、齿轮。前两张的圆角轮廓相同，测试要求至少 65 个完全不透明的
像素颜色不同，并逐字节比较两次齿轮。iOS 26.1 本地实测有 1662 个不同的像素。
本地和远程首绘均报告 `IOSurfaceClientSetSurfaceNotify failed e00002c7`，通知功能尚未验证。
这些用例调用系统框架的方法，未启动 `iconservicesagent` 或验证设置页第二次返回。

### 7.4 首次绘制的顺序

iOS 26.1（23B86）的 `iconservicesagent` 直接链接 Metal、CoreUI 和 IconServices。
该版 Metal 初始化设备数组时读取 `MetalSimulatorEnabled`，按框架路径打开
`MTLSimDriver`，向 `MTLCreateSimulatorDevice` 请求设备，返回非空时才调用
`MTLAddDevice`。本机模拟器共享缓存的索引包含这个驱动。尚未验证系统服务实际
选择的设备，也不能仅根据磁盘上存在一个驱动文件推断它已被加载。

检查 I 本地保持先注册设备、绘制色块和 UIKit 齿轮、再调用 IconServices 的顺序。
远程用例加上 `--icon-first`。此时客户端先加载 CoreUI 和 IconServices，再显式注册
VMIA 设备，检查首次取得的共享上下文，在色块和 UIKit 绘制前完成图标像素检查。
两种顺序都复查上下文和设备是否保持一致。远程客户端把进度和断言写入临时目录，
即便 launchd 只报告退出码，运行器也能输出最后执行的步骤。

在同一种 IOSurface 模式下分别运行带和不带 `--icon-first` 的命令，可以单独比较
两种启动顺序。各次调用都创建独立进程，以免沿用上次的上下文。

```sh
python3 tests/elf-runtime/ios_framebuffer.py "$out/vmia" --metal-only --icon-first
python3 tests/elf-runtime/ios_framebuffer.py "$out/vmia" --remote-metal --icon-first
```

用例只在自建客户端中调整加载和绘制顺序。未向系统服务加载驱动，未修改模拟器共享缓存。
iOS 26.1 上本地、远程各以两种顺序实测通过。图标首绘时两种模式都测得 1662 个不同的
不透明像素，两次齿轮逐字节相同。尚未复测完整桌面或设置页返回。

### 7.5 保留局部复制区域外的 IOSurface 像素

Metal 命令完成时，代理把目标纹理的第 0 层、第 0 个切片整张写回共享页。
原先纹理间复制只在提交前导入源纹理，从缓冲区复制也没有导入目标。
如果 CPU 在两次提交之间改过目标页，矩形外的像素就会被旧纹理覆盖。

现在提交前统一收集需要读取的共享纹理，按纹理对象去重。两种复制只要会保留
目标基底图像的部分像素，就先导入原有内容。整张覆盖时跳过这次目标读取。
导入发生在本次提交的所有绘制命令之前，避免覆盖同一批命令中已经完成的修改。

检查 I 用两个共享页分别保存源和目标，图像是 48×16 BGRA8，每行 256 字节。
每轮都更新源数据和目标底色，等待 fence 后逐字节检查两个页面，包括行末填充和页尾。
下表是同一台 Apple Silicon 主机上新旧后端的实测结果。每组复制区域内部的错误数均为零。

| 来源 | 复制矩形 | 修复前区域外错误字节 | 修复后区域外错误字节 |
| --- | --- | ---: | ---: |
| 纹理 | 17×7，起点 (9, 4) | 2596 | 0 |
| 缓冲区 | 17×7，起点 (9, 4) | 2596 | 0 |
| 纹理 | 47×16，保留右列 | 64 | 0 |
| 缓冲区 | 48×15，保留底行 | 191 | 0 |
| 纹理 | 48×16，完整覆盖 | 0 | 0 |
| 缓冲区 | 48×16，完整覆盖 | 0 | 0 |

旧纹理中个别字节可能恰好与底色相同。用例要求完整匹配，不依赖旧版的错误数量。

### 7.6 macOS 完整启动的 Metal 设备

`boot-darwin / --upper DIR` 在启动 launchd 前把构建目录中的签名
`VMIAMetal.bundle` 安装到写入层的 `System/Library/Extensions`。先复制到同一目录下的
临时目录，再以 `RENAME_EXCL` 发布。保留写入层已有的插件和下层的其他扩展。
更新驱动后用新的写入层回归。指定其他系统卷时由该卷提供驱动。

对使用空白写入层启动的实例执行下列命令。脚本核对插件签名与构建产物的内容，
再由来宾调用 `MTLCreateSystemDefaultDevice`，检查结果属于 `VMIAMetalDevice`。

```sh
sh tests/elf-runtime/darwin_boot_metal.sh "$out/vmia" "$upper" "$control"
```

该测试只验证设备发现。桌面验收还需要核对用户会话、Finder 与 Dock 的存活情况和实际帧缓冲。

### 7.7 模拟器自动发现虚拟 Metal 设备

iOS 26.1（23B86）精简启动时，SpringBoard 和 backboardd 都请求了
`com.apple.metal.simulator` 及对应的进程专用服务。客体没有这些宿主服务。
同一环境下，省略显式注册的客户端从 `MTLCreateSystemDefaultDevice` 得到 nil。
7.4 的显式注册用例无法检测这个问题。

`boot-ios --metal` 是实验选项。它将 RuntimeRoot 和配套程序只读挂载到客体的
`/ios` 和 `/ios/VMIA`，把构建目录中的驱动挂到该根下的
`System/Library/PrivateFrameworks/MTLSimDriver.framework`。较短的根路径使驱动挂载点
不超过 63 字节。驱动是签名的 VMIASimMetal 的副本。原版模拟器和共享缓存保持不变。
切换模式时请使用独立的测试数据目录，避免复用指向不同根路径的应用注册记录。
默认启动继续使用 7.4 描述的系统驱动。本选项需要同时构建 VMIASurfaceRemote。

Metal 调用驱动的 `MTLCreateSimulatorDevice`，驱动只打开 IOAccelVMIA，返回设备给
Metal 自己登记。工厂不能递归查询默认设备。SpringBoard 可在 Objective-C 的
`+load` 期间触发加载，此时驱动的 `+load` 尚未运行。工厂在返回设备前显式执行
可重复的协议注册，否则 `MTLAddDevice` 会因设备不符合 MTLDeviceSPI 而中止。
启用选项时为模拟器的 Child 和 ChildDefaults 写入 `CI_ENABLE_METAL_DAG=0`，
让 Core Image 从源码编译内核。驱动尚未实现函数拼接。

```sh
python3 tests/elf-runtime/ios_framebuffer.py "$out/vmia" --metal-only --icon-first --auto-device
python3 tests/elf-runtime/ios_framebuffer.py "$out/vmia" --remote-metal --icon-first --auto-device
```

第二条纳入检查 I。客户端从自身的 `+load` 请求设备，在 main 中复查对象身份、
设备类和 MTLDeviceSPI，再核对齿轮、返回箭头和重复齿轮的像素。自动发现路径不调用
`vmia_sim_metal_register`。这些检查独立于桌面和实际的图标服务进程。

### 7.8 IOSurface 通知与命令完成

本机 23B86 的 arm64 模拟器 IOSurface 中，`IOSurfaceClientSetSurfaceNotify` 和
`IOSurfaceClientRemoveSurfaceNotify` 直接返回 `0xe00002c7`（不支持）。注册失败时
框架自身打印错误。该调用不会进入 VMIA 的远程服务，不能通过修改服务端通知处理来纠正。
保留原始错误，独立检查它出现后共享像素是否可见。

`ios_metal.m` 在图标测试后，用同一块 64×64 BGRA8 IOSurface 连续完成红色、绿色两次清屏。
每次都在命令缓冲的完成回调内检查状态、只读锁定表面并核对全部 4096 个像素。
只有读回第一帧后才提交第二帧。这里验证命令完成与像素可见性，未实现 IOSurface 通知。

### 7.9 设置首页的图标资源与缓存

第 7.7 节的 `--auto-device` 用例在 iOS 26.1 上还会读取系统
`MobileCoreTypes.bundle` 中的类型声明。通用、辅助功能、相机、主屏幕、搜索、
待机显示和屏幕使用时间使用各自的 `ISGraphicIconConfiguration`。Apple Intelligence
与 Siri 使用类型声明指定的分层图标，从同一目录的 `Assets.car` 加载。

客户端读回八张 64×64 的位图，要求内容互异。取中央 48×48 区域检查不透明像素数
和水平相邻像素的颜色变化，避免把圆角边框和纯色占位当成图案。七个符号图标还要求
足够的绿色通道跨度，辅助功能和屏幕使用时间检查彩色像素。

23B86 的分层图标在两个用例中有明显差异。独立客户端使用空的 XPC 引导端口和
模拟表面，在中央区域测得绿色通道 235–255，彩色像素为 0。保留低对比度警告。
由 launchd 启动、带远程 IOSurface 服务的客户端连续两次测得 64–255 和 1247 个
彩色像素。远程测试要求该图标的绿色通道跨度至少为 40，彩色像素超过 256 个，
仅有白色轮廓会失败。两组配置有多处差异，尚未隔离影响颜色的具体条件。
资源测试通过仍需按[显示验收](40-display.md) 检查实际列表的图标和两次返回。

客户端也在临时目录中用 Foundation 原子写入两版不同的二进制属性列表，每次读回
并核对内容。首次创建和覆盖已有文件会触发不同的文件属性查询，见
[文件系统](03-files.md)。此用例不启动桌面，也不验证图标服务进程的缓存命中。

### 7.10 虚拟 Metal 设备初始化

代理得到套接字时，服务端线程可能刚启动。服务端必须先创建 Metal 上下文和资源表，
任一失败就关闭连接。代理在 `IOServiceOpen` 返回前请求一次设备能力，检查响应状态、
长度、协议版本、线程组上限和二维纹理上限。只有成功后才保存本连接的能力并提供设备。
失败时关闭连接，不切换到其他执行模式。

原服务端自行填充能力，省略了最大线程组大小和二维纹理上限。现在服务端与独立运行的
设备都用 `VMIA_GPU_OP_GET_CAPS`，由同一处填写虚拟设备的限制，代理连接继续保留其
原有注册表编号。驱动分别报告服务查找、打开和能力查询失败。

检查 I 的 `darwin_gpu_proxy.m` 覆盖对端关闭、错误响应、短响应、版本不匹配、上限为零，
再用真实 Metal 队列检查设备能力和像素读回。`darwin_gpu_guest.c` 从客户进程复查上限。
`ios_metal.m` 分开检查 `+load` 和 main 得到的设备、对象身份和最大线程组宽度。
这些检查不能确定此前一次设备获取失败时在哪个阶段返回了空对象，也不代表设置页已完成合成。

### 7.11 图标服务的启动与退出

下列命令流式读取一次启动的 launchd 日志或混合输出。服务未运行或异常退出时返回非零。
检查通过只表示记录中有启动且未发现异常退出，不保证图像可用。

```sh
python3 tests/elf-runtime/ios_icon_agent.py "$log"
```

检查 I 用离线日志覆盖正常退出、只排队未运行，以及服务崩溃后重启但客户端正常退出。
出现异常时列出同一进程在退出前查询失败的服务，去除重复行。日志中进程名可能截断为
`iconservicesage`。独立探针的请求进程在异常退出前多次找不到
`com.apple.containermanagerd.system`。客户端首次查询 `com.apple.lsd.mapdb` 失败
晚于这次退出约 72 毫秒。两者来自不同进程，不能混作同一个错误。

### 7.12 通过系统图标服务取图

下列诊断只在 iOS 26.1 运行。它启动虚拟 Metal、远程 IOSurface、系统容器服务、
图标服务和客户端，不启动桌面或 `lsd`。故障复现独立于检查 I 的图标资源测试。

```sh
python3 tests/elf-runtime/ios_framebuffer.py "$out/vmia" --icon-agent
```

客户端通过 `ISIcon` 按类型依次请求通用、辅助功能、通用，检查每张 64×64 图像
中央 48×48 区域的透明度和颜色，比较两张通用图像是否完全相同。检查同时读取
launchd 的启动和退出记录。不要给服务指定单独的 `StandardErrorPath`。在本次
测试的构建中，该设置使 xpcproxy_sim 的 posix_spawn 返回 0x2d 并以 78 退出。
测试通过启动端保留诊断，检查器优先报告启动失败的具体原因。

在 23B86 精简环境中，去掉 `com.apple.containermanagerd.system` 后，图标服务
两次报告缓存路径查询失败（51），随后把空路径传给 NSURL，因 NSInvalidArgumentException
收到 SIGABRT。客户端仍然取到三张尺寸正确的图像。加入系统容器服务后，图标服务
取得 `systemgroup.com.apple.lsd.iconscache` 并写出可解析的 `__cache_info__`。
未再观察到该退出，但三次取图的中央区域最高 alpha 都是 145，未达到 230 的阈值。
此时诊断仍应失败，防止把占位图判为成功。

另一次实验只添加 `lsd` 和精简的只读应用、扩展目录时，`lsd` 取得了系统容器，
因缺少用户容器而主动退出。再启用 `com.apple.containermanagerd` 后，已观察到
应用和扩展注册。宿主内存保护在客户端取图前停止了该次实验。此处的缓存路径问题
只解释精简环境的退出，尚未验证真实设置页的图标与第二次返回。

### 7.13 先检查 Launch Services 注册，再检查图标

```sh
python3 tests/elf-runtime/ios_framebuffer.py "$out/vmia" --registered-icons
```

该诊断使用全新数据目录，启动第 7.12 节的服务、用户容器服务、`lsd` 和
`com.apple.mobile.installd`。首次建库需要扫描系统应用和扩展，最长等待 900 秒。
宿主内存紧张时可单独运行 `python3 -B tests/elf-runtime/test_ios_icon_agent.py`
验证日志判定。检查 I 只自动运行离线判定，不自动启动这次建库。

客户端先等待 `LSApplicationWorkspace.allApplications` 返回，按标识和路径确认
`com.apple.Preferences`，再查询通用和辅助功能的 `UTType.isDeclared` 并比较三张位图。
启动端检查同一 `lsd` 进程的建库开始与完成记录。遇到 `PartialResultsReturned = YES`
或数据库需要重建的记录，即便收到 `LSNotificationDatabaseSeedingComplete` 也判定失败。
只有下一次完整建库才能清除该状态。该判定适用于冷启动，不能要求复用缓存时重新建库。

23B86 的对照实验将应用目录和 ExtensionKit 扩展目录各缩至 9 项，未启动
`com.apple.mobile.installd`。应用列表在 152.51 秒后返回 7 项，包含设置。日志中
安装服务枚举失败（4099），随后出现部分结果、建库完成通知和 6 次需要重建的提示。
通用、辅助功能、通用三张图中央 48×48 的 RGBA 逐像素相同，最高 alpha 为 145。
这次实验没有验证完整注册后的显示效果。真实设置页需另按[显示验收](40-display.md)
第 7.8 节检查。

同一组只读目录补上安装服务后，重建未再出现部分结果标志，但两份 CSStore
替换已有文件都失败，错误为 NSCocoaErrorDomain 512。目录中保留了旧库及新的
临时文件，随后仍有建库完成通知。检查器也会拒绝系统内容库或会话数据库保存失败的
日志。前面的 NSURLFileSecurityKey 设置错误被系统标注为非致命，单凭该消息无法
确定原子替换失败的原因。

在同样的服务和只读目录下，单独留存上轮测试库并从空库建库。日志中 22 个应用包、
203 个扩展完成注册，`Saved system content database` 和 `_LSSessionSave: saved database`
都出现在同一进程发出完成通知之前。检查器要求两条保存记录都存在，且从最近一次
建库开始计数。三组实测日志分别判为部分结果、保存失败和注册完成。空库实验未覆盖
替换已存在的数据库。

### 7.14 同一进程内的图标服务与直接资源对照

`--registered-icons` 在客户端完成按类型取图后，再做第 7.9 节的八项资源检查。
前一项失败时仍运行后一项，任一失败都会保留非零退出状态。不要预先渲染资源，
以免改变图标服务冷请求的条件。

在 23B86 精简环境中，两份库都保存成功，客户端在 124.58 秒后读到设置。
通用和辅助功能的 `UTType.isDeclared` 都为真，三次按类型取图的最高 alpha 仍为
145。另一次实验复用这个库，2.73 秒后读到设置。首次按类型取图、运行主循环
6 秒后重试、直接读取资源并再运行主循环 6 秒后三次结果一致，中央区域均为占位图。
中间的直接资源检查全部通过，每张图中央 2304 个像素的 alpha 均至少为 230。
辅助功能有 1812 个彩色像素。直接取图时也出现了第 7.8 节的通知错误，单凭该错误
无法判定渲染失败。此结果只对比两条取图路径，不代表设置列表的最终合成结果。

### 7.15 从图标服务的索引核对列表位图

用已停止的 23B86 精简桌面数据目录做离线检查。`cache` 指向包含 `store.index`
的目录。日志和缓存应来自同一次启动，重启图标服务可能清空先前的条目。

```sh
python3 -B tests/elf-runtime/ios_icon_agent.py "$log" --settings-cache "$cache"
```

此检查只识别实测的两种类型摘要、29 点 @3x 描述和第 9 版单层 8 位通道位图。
按摘要查找重复的键和描述，再根据索引给出的 UUID 读取对应的 `.isdata` 文件。
不能用写入顺序推断类型，通用的摘要还对应另一个 60 点条目。索引不明确、
位图长度错误、两张图的中央像素相同或缺乏细节都判为失败。

同一轮设置首页显示灰色占位。服务端已写入两张 87×87 位图，中央 63×63
均有 3969 个像素的 alpha 至少为 230。通用的绿色通道跨度为 118，辅助功能为
123，后者有 2953 个彩色像素。日志中还有 `layer data size zero`，对应文件的
附加数据长度确实为零，但主位图有像素。此检查不能替代客户端读回和界面验收。

### 7.16 区分读取占位图和准备位图

`--registered-icons` 现在先保留第 7.14 节的冷读，再在同一个客户端中调用
`prepareImageForDescriptor:`，最后运行直接资源对照。三项分别输出结果，任一失败
都会使进程返回非零。`--icon-agent` 仍只检查原始冷读。

在 23B86 的已注册测试库中，直接调用 `imageForDescriptor:` 取得
`IFPlaceholderImage`，而 `prepareImageForDescriptor:` 返回 `IFImage`。
同一 32 点 @2x 描述在这两条路径上分别得到 64×64 和 76×76 的图像，后者的
缓存头记录为 38 点 @2x。对照中开启 `ignoreCache` 后，准备操作仍返回图像，
后续普通读取却再次取得占位对象。单独增加等待时间不能替代准备操作。

客户端按各自的原始尺寸读取位图，不缩放，比较中央 48×48。准备后，通用与
辅助功能的 2304 个像素均不透明，1991 个像素有差异，辅助功能有 1610 个
彩色像素。两次通用图像的整张位图相同。三次准备的结果都与紧接着读取的
`CGImageForDescriptor:` 逐像素相同。这组实测的退出值仍为 1，来自保留的冷读
检查。该对照解释了独立客户端为何一直读到占位图，设置应用还需另查异步更新。

### 7.17 用设置列表的描述符重读缓存

在 23B86 精简安装的已注册数据库中对照两个独立测试目录。一个来自第 7.15 节
的实际设置首页，另一个由 `--registered-icons` 的客户端生成。两者都使用虚拟
Metal 和远程 IOSurface。此次复用已有注册结果，没有重跑完整的冷注册流程。

同一类型和尺寸可能对应多个描述符。第 7.15 节的索引检查现在还会核对类型摘要
起点之后 72 字节处的描述符摘要。实测 29 点 @3x 时，默认描述的摘要为
`9E1D8C88-D314-329D-BE0F-1D262142B74B`。加上 `setDrawBorder:YES` 就得到
首页观测到的 `32AFEB06-1183-3764-B197-7B175B199D11`。两种请求生成的通用和
辅助功能文件逐字节相同，每份 30324 字节。即使图像文件存在，也要检查索引键。

客户端在原先的冷读之后、单张准备之前，用带边框的描述分别请求两个图标。
保留第一次取得的图像，调用 `prepareImagesForDescriptors:`，返回后立即检查三项。

- 再读原图像的像素，记录其内容是否改变。允许已有缓存的首次读取直接得到真图。
- 对原图标重新调用 `imageForDescriptor:`，检查 87×87 位图中央 63×63 的不透明度和细节。
- 用同一类型重新创建图标，通过 `CGImageForDescriptor:` 读取，要求整张位图相同。

本次两项首次读取都得到 `IFPlaceholderImage`，准备后原图像保持不变，重读得到
`IFCacheImage`。两张图的不透明像素均从 0 变为 3969，绿色通道跨度分别为 118 和
123，辅助功能有 2953 个彩色像素。新建图标的结果与重读一致。独立的默认描述对照
在运行循环等待 3 秒后再读原图像，仍为占位图。批量准备返回时即可重读的实测
结果不能证明 API 的回调时序，也不能说明设置应用是否收到了更新通知。

该轮 `agent=1 prepared=0 resources=0 list=0`，保留原始冷读失败和非零退出码。
图标服务启动时记录过 `Resetting icon cache ...`，跨启动不能仅凭上一次测试的
文件推断缓存仍可命中。设置进程正在运行时，首页列表与搜索建议的差异仍需独立验证。

### 7.18 将可见图标与服务端位图逐行比对

第 7.17 节的重读验证只覆盖独立客户端。要复查[设置界面](40-display.md#711-分开记录直接返回和经关于本机恢复)，
从同一次运行保留日志、包含 `store.index` 和 `.isdata` 文件的目录及两张稳定截图。
第二次进入通用和经关于本机恢复后回到首页的截图可以一起检查。

```sh
python3 -B tests/elf-runtime/ios_icon_agent.py "$log" --settings-cache "$cache" \
    --settings-frame "$p-toroot2.png" --general-frame "$p-general2.png"
```

两个截图参数均可省略。首页比对通用与辅助功能两行。通用页比对 23B86 精简布局的
八行，每行按类型摘要和带边框的描述符取图。摘要与行名的对应关系来自已保存的
通用页截图和缓存图案的匹配，不能从服务端写入顺序推断。这是该布局的回归基准，
不能独立证明系统为每个设置项选对了图标。截图和系统位图均不提交。

以 1280×720 查看器和 852 点高的屏幕为准，取每行图标中央 16×16 的绿色通道。
用缓存位图中央 63×63 的像素按 4×4 方框取平均，允许半像素的取样偏移和行中心
上下两像素的偏差。先排除通道跨度不足 40 的占位区域，再算归一化互相关。预期图
与截图的相关系数须达到 0.75，并比同页其他图至少高 0.08，以排除图标错位和重复图案。
命令分别报告两个页面，任一页失败都会返回非零。

在第 7.11 节原始记录中，首次进入通用时，八个对应条目在 12:03:38 至 12:03:39
写入。12:03:46 保存的通用页以及第一次从关于本机回到通用的截图仍是八个灰块。
第二、三次进入通用及从关于本机回到通用的四张图均通过，第二次进入的相关系数为
0.827 至 0.953。再次进入时日志中未记录这些条目的新增写入。同期首页两行仍失败。
另取搜索建议中的辅助功能图案和缓存比对，相关系数为 0.874。采样结果不能确定
首页是否收到通知，也不能区分取图、视图更新和合成阶段的故障。

### 7.19 跨进程读取设置首页图标

`ios_framebuffer.py` 增加独立的 `--cross-process-icons` 模式，在 23B86 下使用虚拟
Metal、远程 IOSurface 和图标服务。该模式与 `--registered-icons` 一样先确认启动
服务已能查到设置应用。二者的判定独立，原有冷读检查仍保留。

```sh
python3 -B tests/elf-runtime/ios_framebuffer.py "$vmia" --cross-process-icons
```

1. 原客户端注册 `ISIconManager` 观察者，保留首次获得的通用和辅助功能图像。
2. 启动写入子进程，用第 7.17 节的描述符准备两张图，检查细节和重复读取的结果，
   将两张 87×87 RGBA 位图连续写入测试目录的 `rows.raw`，然后退出。
3. 原客户端分别检查保留的图像和重新取得的图像。先立即检查，再运行主循环两秒
   复查。两次重新读取都必须逐字节匹配写入进程的图像。
4. 再启动全新的读取子进程。它只查询图标，首次获得的像素就必须与参考图相同。
   参考文件只用于比较，不能充当图像输入。最后宿主按类型及描述符摘要查找服务缓存，
   对比完整的 60552 字节，包括边缘区域。

实测沿用原先的虚拟驱动构建和已注册的精简数据目录，独立客户端查询到 7 个应用。
写入与只读子进程均返回 0。原客户端重新取图两次和只读进程首次取图都得到
`IFCacheImage`。两张参考图逐字节匹配独立服务和先前真实设置首页各自的缓存。
保留的 `IFPlaceholderImage` 没有改变。最初的诊断探针同时执行了旧的冷读检查，
总退出码为 1。新用例单独运行跨进程对照，返回 0。未用新模式重跑完整冷注册流程。

首次插入期间观察到的 `iconManager:didInvalidateIcons:` 次数为 0。此计数只作
诊断。缓存失效与新图生成完成是两种事件，不能据此判定通知丢失。测试没有验证
设置首页的图标视图是否重新发起请求，也没有覆盖通用页的返回按钮。

### 7.20 检查占位图之后的异步回调

离线核对 23B86 模拟器的 Preferences 和框架。首页的
`PrimarySettingsListLinkModel.icon` 保存 `IconType`，其中有应用标识和类型标识
两个分支。应用内可见这两个分支构造 `AsyncIconImage` 的调用。仅凭行模型和
`handlePrefetchForItem` 的日志不能确定视图持有哪个图像实例。

`_IconServices_SwiftUI` 的取图路径检查 `imageForDescriptor:` 的结果、占位标志
和 CGImage。遇到占位图时还有 `getImageForImageDescriptor:completion:` 路径。
在 `ISConcreteIcon` 中此方法会重查图像和存储，仍未命中才请求生成。成功回复会用
数据、UUID 和验证令牌构造图像，错误分支可以返回占位图。只有服务端缓存文件
或 `didInvalidateIcons:` 计数，无法判断完成回调传给视图的内容。

`ios_framebuffer.py --async-icons` 单独启动已注册服务的测试流程。沿用 29 点
@3x 带边框的描述符，依次请求通用和辅助功能。初次必须取得占位图，热命中会使
本项检查失败。后台调用异步接口，记录回调类型与耗时，再将回调对象交给主队列。
每行最多等 30 秒。空值、仍为占位图、无有效位图或超时均失败。期间不主动准备
图像，也不用后续查询替换回调结果。宿主检查服务缓存细节并逐字节比较两张完整位图。

已有桌面记录中，首页首次预取发生于场景激活之前。图像附加层长度为零的记录
也在此期间出现，随后场景激活，列表请求新快照。首页初次显示、等待 20 秒和
从通用返回后三帧均有八个灰块。这些记录没有给出具体回调结果。
本次只编译了新客户端并离线复查旧数据。即使独立回调检查通过，仍需在实际
SwiftUI 视图中验证异步任务的完成、状态更新及重新绘制。

### 7.21 虚拟 Metal 的显示请求随命令缓冲调度

旧驱动在编码 `presentDrawable:` 时已经调用了 `present`，即使应用还没有提交命令。
指定时间和最小间隔的两个入口也直接调用了普通显示。提交时驱动先标记 Completed，
再通知调度和完成，导致调度回调读到完成状态。

三个入口现在都通过 `addScheduledHandler:` 保存请求。当前同步桥接没有把可等待的
绘制栅栏交给合成器，因此仍先提交并等待现有栅栏，避免提前暴露共享表面。
随后设置 Scheduled，调用基类的调度通知，再设置 Completed 并调用完成通知。
调度处理程序检查命令缓冲的错误并调用对应的显示方法。时间参数由 drawable 处理。
不提供最小间隔方法的对象回退到调度阶段的普通显示，无法保证最小间隔。
这次没有改变后端提交错误的传递方式，也没有实现异步栅栏交接。

检查 I 的 `ios_metal.m` 将第 7.8 节的同表面清屏扩展为红、绿、蓝三帧，分别注册
普通、指定时间和指定最小间隔的测试 drawable。提交前调用次数必须为零。
完成回调须观察到恰好一次显示且显示时状态为 Scheduled，另核对选择器、时间参数
和每帧全部 4096 个像素。时间参数只用于检查转发，不要求宿主按该时间等待。

离线对照使用相同的虚拟驱动源码，以测试替身代替设备、队列基类和调度处理程序容器。
修改前三个入口都在提交前显示了一次，两个时间参数均丢失。修改后均按顺序调用一次，
两个参数分别保留为 123.5 和 0.125。macOS 双架构驱动、模拟器驱动和四种客户端
配置编译链接通过。未启动模拟器，未运行新三帧像素检查。

23B86 的 Core Image 在 `CI::MetalContext::render_root_node` 中仅在存在目标
drawable 时调用 `presentDrawable:`。尚无运行记录证明设置首页图标或导航栏
经过此分支。仍须独立核对异步图像交付和通用页返回动作。

### 7.22 命令提交失败时不显示旧帧

此前客户端忽略了两次 IOKit 调用的返回码。提交失败、回复不完整甚至没有连接时，
上层也会收到 Completed，调度处理程序会把尚未写入的新帧当成可显示的内容。
现在提交成功还必须收到一个非零栅栏号，直接后端与代理的编号都从 1 开始。
提交失败时不发出等待请求。同步等待失败和提交失败均设置 Error，并将同一个
Metal 错误交给调度和完成通知。底层错误保留 IOKit 返回码。显示处理程序检查
错误后跳过显示，终态上的等待不再重发请求。

检查 I 的 `darwin_metal_schedule.m` 用真实客户端代码和替代的命令队列基类及
IOKit 应答运行，不打开 GPU。旧代码在无连接、提交错误、缺返回标量、零栅栏和
等待失败五种情况下均显示了一次且报告完成。修改后这五种情况都报告错误，
均未显示，调度和完成各通知一次。出错前后同一队列上的两个正常请求均显示一次。
macOS 和模拟器驱动均已编译链接。测试未执行 Apple 私有基类的回调实现，
未覆盖宿主后端没有上报的错误，也未证明设置页遇到了这些错误。

### 7.23 首页齿轮与通用页顶部齿轮

23B86 上两个齿轮共用类型摘要，尺寸和描述符不同。首页行使用 29 点 @3x，
通用页顶部使用 60 点 @3x，对应 180×180 像素。用 `--general-header-frame`
单独指定顶部截图，可与 `--general-frame` 的八个列表图标和 `--settings-frame`
同时检查。按尺寸、缩放、类型、描述符和索引 UUID 查找缓存后，对比查看器中
央 40×40 像素的绿色通道。只适用于固定英文浅色布局的未滚动通用页。
明暗跨度不足 40 或最大相关系数低于 0.75 都失败。

在已有精简安装的同一次桌面记录中，29 点齿轮文件的修改时间为 14:38:17，
60 点齿轮为 14:38:32。初次进入通用和第一次从关于本机回来时，顶部区域绿色值
为 224–227，仍是灰块。第二次进入通用后，顶部与 60 点缓存的相关系数为 0.962，
八个列表图标也分别通过缓存比对。此时返回箭头仍然缺失。首页的 29 点图标区域
在首次显示、等待和第一次返回后均只有 224–225。缓存文件的修改时间与图案匹配
不能证明异步回调交付的时刻，也不能用顶部齿轮的成功代替首页的检查。

### 7.24 虚拟驱动三帧和独立异步取图实测

在 23B86 下沿用之前的运行器，替换为含第 7.21、7.22 节改动的模拟器驱动，
关闭宿主 GPU 直通。将测试进程的临时目录设到可写挂载内，避免只读根目录
导致的缓存写入失败。三种显示请求在提交前均未显示，完成前各显示一次，
显示时状态为 Scheduled。三帧各有 4096/4096 个像素正确。齿轮与返回图案
有 1662 个不透明像素不同，再画齿轮与首次一致。仍有
`IOSurfaceClientSetSurfaceNotify failed e00002c7` 和 Siri 图案对比度低的记录。

在另一个已注册的精简数据目录中运行第 7.20 节的客户端。启动服务在 7.21 秒后
返回 7 个应用，其中包括设置。两行同步查询均返回 `IFPlaceholderImage`。
通用和辅助功能的异步回调分别耗时 1.101 秒和 0.123 秒，主队列均收到
`IFCacheImage`，原对象仍是占位图。两张图合计 60552 字节，逐字节匹配本轮
服务缓存和第 7.19 节的跨进程读图结果。此处验证的是独立客户端收到的图像，
设置应用还需要把回调结果写入视图状态并重绘。

### 7.25 保持图标服务运行时重启设置

该模拟器上的图标服务在启动时记录 `Resetting icon cache`。复用数据目录也要
检查重置事件。为单独考察首次占位图的影响，保留桌面和图标服务，只退出测试
来宾中的设置，重新打开后采集同一布局的首页。

`ios_icon_agent.py` 的 `--relaunch-frame` 需要同次启动的合并日志和
`--settings-cache`。日志须能区分两个设置进程，忽略同一进程的重复生成通知。
两次启动之间，图标服务必须记录写入两张 29 点位图的 UUID 和随后对应的类型
索引。UUID 从本次索引按描述符查找，以排除同类型的 60 点位图。服务重启、
首次打开后重置缓存及缺少写入证据都使检查失败。最后将重启后的首页截图与缓存
比较。可同时传入 `--settings-frame` 检查首轮，两个结果独立报告。

复查第 7.23 节的旧记录，首页两张图的索引写入分别早于设置应用的
`handleSceneWillBecomeActive` 开始约 5.54 秒和 4.95 秒。随后列表因
`Launch Completed` 请求新快照，首页仍未显示图案。服务端写入和列表请求
都不能证明单个图标视图已更新。本轮新驱动的两次桌面测试均因其他虚拟机
负载增长触发保护，第一次设置进程已启动，第二次尚未进入首页。重启设置的
对照仅通过离线用例，尚无同一次桌面启动的完整两进程记录。

### 7.26 首页图标从回调到视图状态的交付

离线核对 23B86 arm64 模拟器的 `_IconServices_SwiftUI`。按绑定表确认 Swift
调用，按 `__objc_selrefs` 确认 Objective-C 选择器。以下地址为该文件的
未滑动地址，不能套用到其他版本。

- 同步取得非占位且含 CGImage 的图像后，0x6028 进入 `withTransaction`。
  占位图分支创建任务，0x6b24 通过 `withCheckedContinuation` 等待图像。
  全局队列上的请求调用 `getImageForImageDescriptor:completion:`，回调在
  0x71bc 调用 `resume(returning:)`。
- 0x6b88 切回执行器，随后检查空对象、占位标志和 CGImage。成功路径在
  0x6c48 进入事务。同步和异步成功路径分别经过 0x9330 和 0x95d4，汇入
  0x734c。0x74fc 创建 SwiftUI.Image，0x7554 写入 SwiftUI.State。
- 两条成功路径有不同的调试消息 `returning iconImage` 和
  `returning updateIconImage`。0x7404 检查是否启用 debug 日志。旧桌面记录
  未捕获这两条消息，不能据此判定任务没恢复。即使记录到消息，记录位置
  也早于状态写入，且单条消息不能识别具体的列表行。

第 7.19 和 7.24 节通过的取图测试都记录了图标服务的 `layer data size zero`。
因此这行日志单独出现不足以解释首页的灰块。应分别检查缓存位图、任务恢复、
视图状态和屏幕更新。

新增 `ios_framebuffer.py --swift-async-icons`，沿用第 7.20 节同一套冷读、
超时、像素和缓存检查，用 Swift 任务等待回调，在 MainActor 上的
`withTransaction` 中交付原对象。与 `--async-icons` 分开运行，每次均须从
占位图开始。若只有 Swift 路径超时，先区分有没有进入图像回调，再核对任务
恢复。若两种都通过，仍要检查真实视图是否持有对应的状态和收到更新。

检查 I 在 macOS 上以普通对象、空值和同步回复三种情况检查线程和对象身份。
三项宿主检查通过。模拟器的 Swift 客户端仅编译链接，未启动来宾。该用例
没有挂载真实视图，也没有模拟视图消失时的任务取消或验证最终画面。

### 7.27 Swift 取图与同一视图重绘的对照

用第 7.24 节的运行器和虚拟驱动，在已注册的精简数据目录中运行 Swift 客户端。
Launch Services 在 22.57 秒后返回七个应用。通用齿轮首次查询返回
`IFPlaceholderImage`，Swift 发起请求，2.086 秒后图标回调得到
`IFCacheImage`。图标服务的 29 点齿轮缓存有 30276 字节，逐字节匹配第 7.24 节
普通主队列收到的位图。约 25 秒后外部虚拟机负载触发宿主保护，测试退出时
尚未观察到主线程读图完成，也未请求辅助功能。没有达到客户端的 30 秒超时。

旧记录把主线程收图日志放在 CGImage 读取和像素复制之后。缺少这条日志
无法区分任务未恢复、进入事务时阻塞与读取图像未完成。现分别记录
`resume(returning:)` 返回、MainActor 恢复、进入事务、主线程接收及读完像素。
恢复调用和主线程可以并发，不能要求两条日志总是按同一次序出现。

在宿主单独回放两张已保存的真实位图。并发请求按辅助功能、通用的顺序交付，
两张图均在主线程读回，与独立跨进程结果的 60552 字节一致。另一个宿主对照
用 `ImageRenderer` 首先绘制 29 点 @3x 灰块。保持同一个渲染器和内容根节点，
回调在事务内经绑定修改 `@State`。每张图的视图求值两次，观察到一次失效通知，
第二次绘制的像素均与输入逐字节一致。此对照没有使用设置进程的列表视图。

检查 I 的 `ios_metal_async.swift` 用合成图案验证上述状态更新。独立运行
编译得到的 `I.icon-continuation` 时还可传入第 7.19 节生成的 `rows.raw`。
以 `-DVMIA_ICON_DELIVERY_CHECK` 为模拟器构建单独的入口时无需图标服务。
状态更新、失效通知和实际绘制分别检查，重新创建视图不能代替原视图重绘。

### 7.28 从取图回调到 Swift 协作线程池

加上分段记录后，在 23B86 精简来宾重测。Launch Services 2.91 秒返回七个
应用，齿轮从占位图开始。图标服务 0.550 秒后返回 `IFCacheImage`，缓存位图
的 30276 字节仍与普通主队列结果一致。`resume(returning:)` 已经返回，
客户端一直泵主运行循环，30 秒后检查 `finished` 失败。还没有到 MainActor
恢复、进入事务或读像素这三步。这里的超时来自客户端自己的检查。

用单进程消除注册、图标服务、屏幕和远程 IOSurface 的影响。检查 I 也执行
以下用例。可加 `--cache` 指定 Simulator 缓存目录。

```sh
python3 -B tests/elf-runtime/ios_framebuffer.py "$vmia" --swift-delivery
```

旧运行器只打印恢复调用已返回，随后等待主线程收图超时。另一个对照只传
整数。主队列、新的 MainActor 任务、后台 GCD 到主队列及同步恢复都能执行。
已挂起的整数任务和 `Task.detached` 均未观察到执行结果。在同一运行器中
仅加入独立的队列和线程标记仍然失败。跟踪显示回调和恢复调用返回之间
`workq_kernreturn` 返回了内部错误 -95。

根据 [XNU 工作队列接口](https://github.com/apple-oss-distributions/xnu/blob/main/bsd/pthread/workqueue_syscalls.h)
和 [请求处理](https://github.com/apple-oss-distributions/xnu/blob/main/bsd/pthread/pthread_workqueue.c)，
普通请求操作号为 0x20，协作请求走 0x30。两者的 QoS 可以相同。VMIA
在请求入口区分线程池，启动和复用线程时都将 0x01000000 传回协作线程。
派发失败的任务放回原队列。仍使用 VMIA 原有线程数上限，未实现 XNU
完整的协作并发度决策。快照布局见 11-snapshot.md。

补上 0x30 入口后，同一个整数程序收到了 42，分离任务也执行了。
`--swift-delivery` 的后台队列、分离任务、空值、同步交付和原视图重绘均通过。
单独传入之前保存的两张真实位图再测，两次状态更新和重绘后的像素均匹配。
加入分离任务用例后，记录里 QoS 4 的协作派发有两次新建和三次复用。仍有一次
`IOSurfaceClientSetSurfaceNotify failed e00002c7`。该警告没有阻止这次绘制。
此用例只验证单进程状态更新，桌面上两次真实返回仍须独立核对。

### 7.29 从真实回调更新已绘制的 SwiftUI 行

第 7.28 节的单进程重绘和跨进程接收原来分别检查。现在
`ios_framebuffer.py --swift-async-icons` 对通用和辅助功能各自先显示
`IFPlaceholderImage` 的 CGImage，保持同一个 `ImageRenderer`、根视图和
`Image`。在 Swift 主执行器的事务内直接用回调对象的 CGImage 写入绑定。
不重新查询图标服务。离开事务后等待失效通知，检查视图重新求值，比较前后
两张 87×87 的位图。新画面必须与占位图不同，且与回调像素逐字节一致。
最后独立比较两行的完整位图与缓存索引指向的文件。

单进程 `--swift-delivery` 也使用同一个渲染器实现。初始灰块改用位图，
避免通过切换视图分支触发更新。写入前尝试读取刷新结果必须失败。宿主用
合成图案及两张旧的真实位图验证了此路径。测试客户端不使用设置页的列表或
导航控制器，仍需桌面截图和触摸事件作独立验收。

把第 7.27 节的两项宿主对照合在一起。从 Objective-C 并发请求两张旧位图，
让辅助功能先于通用返回。随后按通用、辅助功能的顺序读回两个原视图，
重绘的 60552 字节与第 7.19 节的独立取图结果完全一致。普通与 Swift 两种
模拟器客户端均编译通过。首次在来宾中尝试时，宿主内存保护在客户端查询
Launch Services 前中止了启动。仍待在来宾中验证从跨进程回调到重绘的全过程。

### 7.30 协作队列修复后的跨进程冷读和重绘

用包含第 7.28 节协作队列修复的运行器和第 7.29 节的客户端，在已完成注册的 23B86
精简数据目录中保留旧缓存副本，从空图标缓存启动。关闭宿主 GPU 路径。
Launch Services 在 3.10 秒后返回七个应用和设置的路径。独立的
`iconservicesagent` 进入运行态。通用和辅助功能逐一经历了以下过程。

| 29 点 @3x | 回调拿到 IFCacheImage | 主线程事务收到对象 | 重绘后匹配的字节数 |
| --- | ---: | ---: | ---: |
| 通用 | 0.723 秒 | 0.724 秒 | 30276 |
| 辅助功能 | 0.128 秒 | 0.128 秒 | 30276 |

两行开始时都绘出了占位图，结束时原对象的 placeholder 仍然为真。每次
`resume` 后都观察到 MainActor 恢复、事务内写入、原视图失效和重绘。
客户端正常退出，结果与新建索引中的两张图、第 7.19 节独立读图和第 7.24 节
主队列回调的 60552 字节全部一致。仍记录了一次
`IOSurfaceClientSetSurfaceNotify failed e00002c7`。这次它没有阻止重绘。
该检查不能覆盖设置首页的列表复用、同时请求多行或完整的窗口合成。
